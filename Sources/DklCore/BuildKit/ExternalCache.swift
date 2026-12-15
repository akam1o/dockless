import CDockless
import DocklessKit
import Foundation

// BuildKit cacheconfig.v0 inside an OCI manifest. Cache records use the
// worker's own operation keys. An imported index is scoped to one solve.
final class ExternalCache: @unchecked Sendable {
    static let type = "application/vnd.buildkit.cacheconfig.v0"
    static let layerType = "application/vnd.oci.image.layer.v1.tar+gzip"
    struct Descriptor: Codable {
        let mediaType: String
        let digest: String
        let size: Int64
    }
    struct Manifest: Decodable {
        let config: Descriptor
        let layers: [Descriptor]
    }
    struct Layer: Codable {
        let blob: String
        let parent: Int
        let annotations: Annotations
        struct Annotations: Codable {
            let mediaType: String
            let diffID: String
            let size: Int64
        }
    }
    struct Record: Codable {
        let digest: String
        let layers: [Result]
        struct Result: Codable { let layer: Int }
    }
    struct Index: Codable {
        var layers: [Layer] = []
        var records: [Record] = []
    }
    private let lock = NSLock()
    private var snapshots: [String: [String]] = [:]
    private var sources: [Source] = []
    private var loaded = Set<String>()
    private let pin = "cache-" + UUID().uuidString
    deinit { Store.unpin(pin) }

    static func validate(_ entry: Bk_Exporter, export: Bool) throws {
        let name = entry.kind == "local" ? (export ? "dest" : "src") : "ref"
        guard ["local", "registry"].contains(entry.kind), let value = entry.attrs[name], !value.isEmpty,
            ["min", "max"].contains(entry.attrs["mode"] ?? "min"), (entry.attrs["compression"] ?? "gzip") == "gzip",
            entry.attrs["oci-mediatypes"] != "false", entry.attrs["image-manifest"] != "false"
        else { throw Failure("unsupported cache options for " + entry.kind) }
    }

    func load(_ entries: [Bk_Exporter], session: BuildStream, warning: ((Data) -> Void)?) throws {
        try lock.withLock {
            for entry in entries {
                try Self.validate(entry, export: false)
                let key = Store.sha256(try entry.serializedData())
                if loaded.contains(key) { continue }
                let source = try Source(entry, session)
                // A cache may be absent on the first build. Reject invalid
                // options, but never use a partially loaded index or fail the
                // solve just because an optional import was unavailable.
                do {
                    try source.load()
                    sources.append(source)
                } catch {
                    let reason = (error as? Failure)?.message ?? "cannot read cache index"
                    let message = "Skipping \(entry.kind) cache import: \(reason.prefix(256))"
                    try warning?(
                        Bk_VertexWarning.with {
                            $0.vertex = "sha256:" + key
                            $0.level = 1
                            $0.short = Data(message.utf8)
                        }.serializedData())
                }
                loaded.insert(key)
            }
        }
    }

    func collect(_ stage: Build.Stage) {
        guard !stage.diffs.isEmpty else { return }
        lock.withLock {
            snapshots[stage.key] = stage.diffs
            Store.withLayersLock(exclusive: false) { Store.pin(pin, [], layers: stage.diffs) }
        }
    }

    func restore(_ stage: inout Build.Stage) throws -> Bool {
        for source in lock.withLock({ sources }) {
            guard let layers = try source.chain(stage.key) else { continue }
            let diffs = layers.map { $0.annotations.diffID }
            let chains = Store.chainIDs(diffs).map { Store.home + "/chains/" + $0.dropFirst(7) }
            Store.withLayersLock(exclusive: false) { Store.pin(stage.pin, chains, layers: diffs) }
            Store.mkdirs(Store.home + "/chains")
            Store.mkdirs(Store.home + "/layers")
            var parent: String?
            for (i, layer) in layers.enumerated() {
                let chain = chains[i]
                try Store.withLock(String(layer.blob.dropFirst(7))) {
                    if Layers.chainOK(chain), Store.exists(Store.home + "/tar-metadata/" + diffs[i].dropFirst(7)) { return }
                    let blob = try source.blob(layer.blob, layer.annotations.size)
                    defer { Store.rmrf(blob.path) }
                    try Layers.importLayer(parent: parent, blob: blob.path, diffID: diffs[i], out: chain)
                }
                parent = chain
            }
            stage.chain = parent
            stage.diffs = diffs
            try Build.Builder.resetRoot(&stage)
            stage.snap = stage.key
            return true
        }
        return false
    }

    func export(_ entry: Bk_Exporter, images: [String: String], session: BuildStream) throws -> String? {
        let finals = images.values.map { Store.diffIDs(ofImage: Store.home + "/i/" + $0) }
        let records = lock.withLock { snapshots }.filter { _, diffs in
            entry.attrs["mode"] == "max" || finals.contains { $0.starts(with: diffs) }
        }
        let output = try OCIOutput()
        try output.prepareCache(records)
        if entry.kind == "registry" {
            try RegistryPush(entry.attrs["ref"]!).push(output, using: session)
            return nil
        }
        for blob in output.blobs.values {
            try CacheStream.transfer(session, store: entry.attrs["dest"]!, digest: blob.digest, file: blob.file, size: Int64(blob.size), upload: true)
        }
        return String(decoding: try JSONSerialization.data(withJSONObject: output.root.descriptor), as: UTF8.self)
    }

    private final class Source {
        let entry: Bk_Exporter
        let session: BuildStream
        let registry: Registry.Client?
        let temp: OCIOutput
        var index = Index()
        var keys: [String: Int] = [:]
        init(_ entry: Bk_Exporter, _ session: BuildStream) throws {
            self.entry = entry
            self.session = session
            temp = try OCIOutput()
            if entry.kind == "registry" {
                let ref = entry.attrs["ref"]!
                let remote = try RegistryPush(ref)
                registry = Registry.Client(Store.Ref(ref)) { challenge in
                    try remote.authorization(challenge, session: session, pullOnly: true)
                }
            } else {
                registry = nil
            }
        }

        func blob(_ digest: String, _ size: Int64) throws -> URL {
            guard Store.validDigest(digest), size > 0, size <= Registry.maxBlob else { throw Failure("invalid cache descriptor") }
            if let registry {
                return URL(fileURLWithPath: try registry.blob(digest, size: UInt64(size)))
            }
            let file = temp.directory.appendingPathComponent(UUID().uuidString)
            try CacheStream.transfer(session, store: entry.attrs["src"]!, digest: digest, file: file, size: size, upload: false)
            let got = try temp.hash(file)
            guard "sha256:" + got.0 == digest, got.1 == size else { throw Failure("cache blob digest or size mismatch") }
            return file
        }

        func load() throws {
            let data: Data
            if let registry {
                let ref = registry.ref
                let result = try registry.get(ref.base + "/v2/" + ref.repo + "/manifests/" + ref.tag, accept: OCIOutput.manifestType)
                guard result.status == 200 else { throw Failure("cache manifest: HTTP " + String(result.status)) }
                data = result.body
            } else {
                guard let digest = entry.attrs["digest"], Store.validDigest(digest) else { throw Failure("missing local cache digest") }
                let file = temp.directory.appendingPathComponent("manifest")
                try CacheStream.transfer(session, store: entry.attrs["src"]!, digest: digest, file: file, size: Int64(Registry.maxDoc), upload: false)
                data = try Data(contentsOf: file)
                guard "sha256:" + Store.sha256(data) == digest else { throw Failure("cache manifest digest mismatch") }
            }
            let manifest = try JSONDecoder().decode(Manifest.self, from: data)
            let config = manifest.config
            guard config.mediaType == ExternalCache.type, config.size <= Registry.maxDoc, Store.validDigest(config.digest) else { throw Failure("invalid cache config") }
            try Store.withLock(String(config.digest.dropFirst(7))) {
                let file = try blob(config.digest, config.size)
                defer { Store.rmrf(file.path) }
                index = try JSONDecoder().decode(Index.self, from: Data(contentsOf: file))
            }
            let descriptors = Dictionary(manifest.layers.map { ($0.digest, $0) }, uniquingKeysWith: { first, _ in first })
            for layer in index.layers {
                guard Store.validDigest(layer.blob), Store.validDigest(layer.annotations.diffID),
                    let desc = descriptors[layer.blob], desc.mediaType == ExternalCache.layerType, desc.size == layer.annotations.size
                else { throw Failure("invalid cache layer") }
            }
            for record in index.records where Store.validDigest(record.digest) {
                keys[String(record.digest.dropFirst(7))] = record.layers.first?.layer
            }
        }

        func chain(_ key: String) throws -> [Layer]? {
            guard var idx = keys[key] else { return nil }
            var result: [Layer] = []
            var seen = Set<Int>()
            while idx != -1 {
                guard index.layers.indices.contains(idx), seen.insert(idx).inserted, seen.count <= 4096 else { throw Failure("invalid cache layer chain") }
                let layer = index.layers[idx]
                result.append(layer)
                idx = layer.parent
            }
            guard !result.isEmpty else { throw Failure("empty cache chain") }
            return result.reversed()
        }
    }
}
