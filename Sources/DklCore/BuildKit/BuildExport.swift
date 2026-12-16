import Foundation
import NIOCore
import SwiftProtobuf

extension BuildCoordinator {
    func export(_ output: Output, job: Job, channel: Channel, response: inout [String: String]) throws {
        let request = job.request
        let id = output.id
        let exporters = try Self.exporters(request)
        condition.lock()
        var snapshot = job.history
        snapshot.completed = BuildHistory.now()
        let provenance = job.attest ? snapshot : nil
        let captures = job.provenance
        let scanner = job.scanner
        condition.unlock()
        var sboms = [String: [OCIOutput.JSON]]()
        if let scanner {
            guard exporters.contains(where: { $0.kind == "oci" || $0.attrs["push"] == "true" }) else {
                throw Failure("SBOM requires an OCI or registry output")
            }
            let mux = try waitForSession(request.session, channel)
            let policy = request.policySession.isEmpty ? nil : SourcePolicy(session: mux, sources: job.sources)
            for (arch, image) in output.images {
                let step = start(job, "[linux/" + arch + "] generating SBOM using " + scanner.generator)
                defer { step() }
                sboms[arch] = try scanner.scan(image, sources: job.sources, policy: policy, step: step)
            }
        }
        var digest = "sha256:" + id
        var configDigest = digest
        for (index, exporter) in exporters.enumerated() {
            let finish = start(job, "exporting to " + exporter.kind)
            defer { finish() }
            let push = exporter.attrs["push"] == "true"
            var oci: OCIOutput?
            let archive = exporter.kind == "oci" || exporter.kind == "docker"
            if archive || push {
                let image = try OCIOutput()
                try image.prepare(
                    output.images, attrs: exporter.attrs, provenance: provenance, captures: captures, sources: job.sources, sboms: sboms, cache: job.cache,
                    docker: exporter.kind == "docker")
                oci = image
                digest = image.root.digest
                if let config = image.imageConfig, output.images.count == 1 {
                    configDigest = config.digest
                }
                if push {
                    let names = (exporter.attrs["name"] ?? "").split(separator: ",")
                    guard !names.isEmpty else { throw Failure("registry push requires a name") }
                    let mux = try waitForSession(request.session, channel)
                    for name in names { try RegistryPush(String(name)).push(image, using: mux) }
                }
            }
            if archive || exporter.kind == "local" || exporter.kind == "tar" {
                let mux = try waitForSession(request.session, channel)
                if let oci, exporter.kind == "oci", exporter.attrs["tar"] == "false" {
                    for blob in oci.blobs.values {
                        try CacheStream.transfer(mux, store: "export", digest: blob.digest, file: blob.file, size: Int64(blob.size), upload: true, exporting: true)
                    }
                    // The client writes index.json after receiving the descriptor.
                    response["containerimage.descriptor"] = try JSONSerialization.data(withJSONObject: oci.root.descriptor).base64EncodedString()
                    if let name = exporter.attrs["name"], !name.isEmpty { response["image.name"] = name }
                } else {
                    try FileSend.export(mux, index: index, exporter: exporter, images: output.images, oci: oci)
                }
            }
        }
        Store.withLock("refs") {
            for name in output.names { Store.writeRef(name, output.images) }
        }
        response["containerimage.digest"] = digest
        response["containerimage.config.digest"] = configDigest
        // Inline records are part of each image config, not a separate cache manifest.
        for entry in request.cache.exports where entry.kind != "inline" {
            let step = start(job, "exporting cache to " + entry.kind)
            defer { step() }
            let mux = try waitForSession(request.session, channel)
            if let descriptor = try job.cache.export(entry, images: output.images, session: mux) {
                response["cache.manifest"] = descriptor
            }
        }
    }

    static func exporters(_ req: Bk_Solve) throws -> [Bk_Exporter] {
        guard req.cache.exportRef.isEmpty, req.cache.importRefs.isEmpty else { throw Failure("legacy cache options unsupported") }
        guard req.cache.exports.filter({ $0.kind == "local" }).count <= 1 else { throw Failure("multiple local cache destinations unsupported") }
        for entry in req.cache.exports { try ExternalCache.validate(entry, export: true) }
        var outputs = req.exporters
        if outputs.isEmpty && !req.exporter.isEmpty {
            outputs.append(
                Bk_Exporter.with {
                    $0.kind = req.exporter
                    $0.attrs = req.attrs
                })
        }
        for output in outputs {
            guard ["image", "moby", "docker", "local", "tar", "cacheonly", "oci"].contains(output.kind),
                output.attrs["push"] != "true" || ["moby", "image"].contains(output.kind)
            else {
                throw Failure("unsupported BuildKit exporter: " + output.kind)
            }
        }
        return outputs
    }
}
