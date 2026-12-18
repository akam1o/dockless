import Foundation
import NIOCore
import SwiftProtobuf

extension BuildCoordinator {
    // raw: a build request's own definition, not a frontend's or a gateway client's solve
    func execute(
        _ job: Job, _ frontend: String, _ opts: [String: String], _ definition: Data, _ inputs: [String: Data], _ channel: Channel, lazy: Bool = false, raw: Bool = false
    ) throws
        -> Output
    {
        if let size = opts["shm-size"], Int64(size).map({ $0 >= 0 }) != true { throw Failure("invalid /dev/shm size") }
        var maximum = false
        if let value = opts["attest:provenance"] {
            for option in value.split(separator: ",") {
                if option.hasPrefix("mode=") && option != "mode=min" {
                    guard option == "mode=max" else { throw Failure("unsupported provenance mode") }
                    maximum = true
                }
                if option.hasPrefix("version=") && option != (value.split(separator: ",").contains("mode=max") ? "version=v1" : "version=v0.2") {
                    throw Failure("unsupported provenance version for mode")
                }
            }
        }
        let scanner = try opts["attest:sbom"].map(SBOMScanner.init)
        if scanner != nil, ["BUILDKIT_SBOM_SCAN_CONTEXT", "BUILDKIT_SBOM_SCAN_STAGE"].contains(where: { opts["build-arg:" + $0] != nil }) {
            throw Failure("only final-image SBOM scans are supported")
        }
        if !frontend.isEmpty {
            condition.lock()
            job.scanner = scanner
            job.attest = opts["attest:provenance"] != nil
            job.history.frontend = frontend
            job.history.attrs = BuildHistory.attributes(opts)
            condition.unlock()
        }
        let req = job.request
        let mux = try waitForSession(req.session, channel)
        try job.cache.load(req.cache.imports, session: mux) { [self] in warning(job, $0) }
        let policy = req.policySession.isEmpty ? nil : SourcePolicy(session: mux, sources: job.sources)
        let dir = NSTemporaryDirectory() + "dockless-build-" + UUID().uuidString
        try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        var retained = false
        defer { if !retained { Store.rmrf(dir) } }
        let context = dir + "/context"
        if definition.isEmpty && inputs["context"] == nil && opts["context"] == nil {
            try FileSync.receive(mux, name: "context", into: context)
        }
        let exporters = try Self.exporters(req)
        let (epoch, unclamped) = try ImageTimes.sharedEpoch(exporters, options: opts)
        // the solve's image held by the build when an output may replace it with one of other times
        let rewrites = try exporters.contains { try ImageTimes.bool($0.attrs["rewrite-timestamp"], key: "rewrite-timestamp") }
        let hold = unclamped || rewrites ? job.hold : nil
        var epochs: [String: Int64] = [:]  // (each platform's image's, and the frontend's own)
        var frontendEpochs: [String: Int64] = [:]
        var names: [String] = []
        for exporter in exporters where ["image", "moby"].contains(exporter.kind) {
            names += (exporter.attrs["name"] ?? "").split(separator: ",").map(String.init)
        }
        let df = dir + "/dockerfile"
        if definition.isEmpty {
            guard frontend == "dockerfile.v0" else { throw Failure("unsupported frontend \(frontend)") }
            let file = opts["filename"] ?? "Dockerfile"
            guard file.utf8.allSatisfy({ (32...126).contains($0) }) else { throw Failure("unsupported Dockerfile name") }
            var include = [file, file + ".dockerignore"]
            if file == "Dockerfile" { include.append("dockerfile") }
            let done = start(job, "[internal] load build definition from " + file)
            defer { done() }
            if inputs["dockerfile"] == nil && (opts["context"] == nil || opts["dockerfilekey"] != nil) {
                try FileSync.receive(mux, name: "dockerfile", into: df, include: include)
            }
        }
        if opts.keys.contains(where: { $0.hasPrefix("attest:") && $0 != "attest:provenance" && $0 != "attest:sbom" }) { throw Failure("unsupported attestation type") }
        if !(opts["platform"] ?? "").contains(","), opts["attest:provenance"] == nil, scanner == nil,
            exporters.contains(where: { $0.attrs.keys.contains { $0.hasPrefix("annotation-index.") } })
        {
            throw Failure("index annotations not supported for single platform export")
        }
        var images: [String: String] = [:]
        var resultMetadata: [String: Data] = [:]
        var resultDefinition = definition
        for platform in (opts["platform"] ?? "linux/arm64").components(separatedBy: ",") {
            var options = opts
            options.removeValue(forKey: "attest:sbom")
            let arch: String
            if let native = try? Build.architecture(platform) {
                arch = native
                options["platform"] = "linux/" + native
            } else {
                // TARGETPLATFORM may describe a cross-compile target. The guest
                // frontend parses it, while every executable LLB op still has
                // to select a supported Linux worker via BUILDPLATFORM.
                guard definition.isEmpty, !platform.isEmpty, opts["platform"] == platform,
                    exporters.allSatisfy({ $0.kind == "cacheonly" })
                else { throw Failure("unsupported build platform \(platform)") }
                arch = "arm64"
            }
            if definition.isEmpty {
                let fe = DockerfileFrontend(context: context, dockerfile: df, options: options, arch: arch, session: mux)
                fe.capture = maximum
                fe.epoch = epoch
                fe.hold = hold
                fe.deferResult = lazy && inputs["context"] == nil && !(opts["platform"] ?? "").contains(",") && opts["requestid"] == nil
                fe.cache = job.cache
                fe.policy = policy
                fe.sources = job.sources
                try linkInputs(inputs, options: opts, to: fe)
                fe.progress = { [self] in start(job, $0) }
                fe.warning = { [self] in warning(job, $0) }
                let image = try fe.run()
                let resolved = try fe.metadata[ImageTimes.epochKey].flatMap { try ImageTimes.parseEpoch(String(decoding: $0, as: UTF8.self), key: "SOURCE_DATE_EPOCH") }
                frontendEpochs[arch] = resolved
                epochs[arch] = epoch ?? resolved
                if maximum {
                    condition.lock()
                    job.provenance[arch] = BuildProvenance(options: options, definition: fe.definition)
                    condition.unlock()
                }
                if image.isEmpty { return Output(id: "", names: [], images: [:], metadata: fe.metadata) }
                if let pending = fe.evaluation {
                    retained = true
                    let evaluation = BuildEvaluation {
                        defer { Store.rmrf(dir) }
                        return try pending.value()
                    }
                    job.sources.retainDirectory(dir)
                    var metadata = fe.metadata
                    // Buildx forwards buildinfo to each dependent as input metadata.
                    // The opaque reference is live only during the producing job.
                    metadata["containerimage.buildinfo"] = try JSONEncoder().encode(["dockless.ref": image])
                    var out = Output(id: image, names: names, images: [arch: image], metadata: metadata, definition: fe.definition, evaluation: evaluation)
                    (out.epochs, out.frontendEpochs, out.unclamped) = (epochs, frontendEpochs, unclamped)
                    return out
                }
                images[arch] = image
                if !(opts["platform"] ?? "").contains(",") {
                    resultDefinition = fe.definition.isEmpty ? try BuildSources.snapshotDefinition(image, arch: arch) : fe.definition
                    resultMetadata = fe.metadata
                    resultMetadata["containerimage.config"] = try Data(contentsOf: URL(fileURLWithPath: Store.home + "/i/" + image + "/config.json"))
                }
            } else {
                let builder = Build.Builder()
                builder.buildSession = mux
                builder.sources = job.sources
                builder.externalCache = job.cache
                builder.progress = { [self] in start(job, $0) }
                builder.secretProvider = { try SessionCall.secret(mux, $0) }
                builder.sourceRoot = { try job.sources.resolve($0, session: mux) }
                builder.targetArch = arch
                builder.holdImage = hold
                let graph = try LLBGraph(definition)
                builder.checkedImages = try policy?.check(graph, arch: arch) ?? [:]
                // a client's own LLB with no frontend (buildctl): the image BuildKit's exporter makes of it
                // (with the solver's inline cache records, and its steps for rewrite-timestamp), the
                // only one registered
                if raw { builder.resultConfig = { st, inline in try ImageTimes.rawConfig(st, epoch: epoch ?? nil, inlineCache: inline) } }
                let (output, id) = try builder.solve(graph, noCache: opts["no-cache"] != nil)
                if raw, let result = builder.result {
                    epochs[output] = epoch ?? nil
                    ImageTimes.writeNumber(Int64(min(result.baseLayers.count, result.diffs.count)), ImageTimes.baseFile, to: Store.home + "/i/" + id)
                }
                images[output] = id
            }
        }
        guard let id = Registry.preferredImage(images) else { throw Failure("missing build image") }
        var out = Output(id: id, names: names, images: images, metadata: resultMetadata, definition: resultDefinition)
        (out.epochs, out.frontendEpochs, out.unclamped) = (epochs, frontendEpochs, unclamped)
        return out
    }

    private func linkInputs(_ inputs: [String: Data], options opts: [String: String], to fe: DockerfileFrontend) throws {
        fe.inputs = inputs
        // Bake attaches the producer config to linked inputs. Reuse the
        // completed snapshot instead of running its graph a second time.
        for key in inputs.keys {
            guard let raw = opts["input-metadata:" + key],
                let meta = try? JSONDecoder().decode([String: Data].self, from: Data(raw.utf8)),
                let config = meta["containerimage.config"]
            else { continue }
            if let info = meta["containerimage.buildinfo"],
                let decoded = try? JSONDecoder().decode([String: String].self, from: info),
                let link = decoded["dockless.ref"]
            {
                let parent = linkedOutput(link)
                guard let parent, let value = parent.evaluation, let platform = parent.images.keys.first else {
                    throw Failure("linked build result expired")
                }
                fe.links[link] = value
                fe.inputs[key] = try BuildSources.snapshotDefinition(link, arch: platform, linked: true)
                continue
            }
            let id = Store.sha256(config)
            let dir = Store.home + "/i/" + id
            if Store.isImage(dir) { fe.inputs[key] = try BuildSources.snapshotDefinition(id, arch: Store.arch(ofImage: dir)) }
        }
    }
}
