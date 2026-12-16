import Foundation
import NIOCore
import SwiftProtobuf

// Control.Solve, Status and the gateway calls arrive on separate HTTP/2 streams.
// The build id is the client's Solve ref, never a path in the store.
final class BuildCoordinator: @unchecked Sendable {
    private struct Output {
        let id: String
        let names: [String]
        let images: [String: String]
        var metadata: [String: Data] = [:]
        var definition = Data()
        var evaluation: BuildEvaluation?
        func resolved() throws -> Output {
            guard let evaluation, let arch = images.keys.first else { return self }
            let final = try evaluation.value()
            return Output(id: final, names: names, images: [arch: final], metadata: metadata, definition: definition)
        }
    }
    private final class Job: @unchecked Sendable {
        let sources = BuildSources()
        let cache: ExternalCache
        var roots: [String: String] = [:]
        var pending: [String: Output] = [:]
        let request: Bk_Solve
        var result: Result<Output?, Error>?
        var events: [Bk_Progress] = []
        var logBytes = 0
        var finished = false
        var attest = false
        var scanner: SBOMScanner?
        var provenance = [String: BuildProvenance]()
        var history: Bk_HistoryRecord
        init(_ request: Bk_Solve) {
            self.request = request
            cache = ExternalCache(exports: request.cache.exports)
            history = Bk_HistoryRecord.with {
                $0.ref = request.ref
                $0.created = BuildHistory.now()
                $0.frontend = request.frontend
                $0.attrs = BuildHistory.attributes(request.options)
                $0.exporters = request.exporters.map { output in Bk_Exporter.with { $0.kind = output.kind } }
            }
        }
    }
    private let condition = NSCondition()
    private var jobs: [String: Job] = [:]
    private var sessions: [String: BuildStream] = [:]
    private let version = Bk_Version.with {
        $0.package = "dockless"
        $0.version = "v0.35.2"
    }
    var worker: Bk_Worker {
        Bk_Worker.with {
            $0.id = "dockless"
            $0.labels = ["org.mobyproject.buildkit.worker.snapshotter": "dockless", "org.mobyproject.buildkit.worker.moby.host-gateway-ip": API.gateway]
            $0.version = version
            $0.platforms = (Store.amd64Runner == nil ? ["arm64"] : ["arm64", "amd64"]).map { arch in
                Bk_Platform.with {
                    $0.arch = arch
                    $0.os = "linux"
                }
            }
        }
    }
    func add(_ id: String, _ mux: BuildStream) throws {
        condition.lock()
        defer { condition.unlock() }
        guard sessions[id] == nil else { throw Failure("duplicate BuildKit session") }
        sessions[id] = mux
        condition.broadcast()
    }
    func remove(_ id: String) {
        condition.lock()
        sessions.removeValue(forKey: id)
        condition.unlock()
    }
    private func wait<T>(_ channel: Channel, seconds: Double = 20, _ get: () -> T?) throws -> T {
        let deadline = Date(timeIntervalSinceNow: seconds)
        condition.lock()
        defer { condition.unlock() }
        while channel.isActive && deadline.timeIntervalSinceNow > 0 {
            if let value = get() { return value }
            _ = condition.wait(until: Date(timeIntervalSinceNow: 0.5))
        }
        throw Failure("BuildKit: timed out or disconnected")
    }

    private func warning(_ job: Job, _ bytes: Data) {
        condition.lock()
        job.history.warnings += 1
        job.events.append(Bk_Progress.with { $0.warnings = [bytes] })
        condition.broadcast()
        condition.unlock()
    }

    // Retain events until Status attaches. The client may open the streams in either order.
    private func start(_ job: Job, _ name: String) -> BuildStep {
        var vertex = Bk_Vertex()
        vertex.digest = "sha256:" + Store.sha256(Data(UUID().uuidString.utf8))
        vertex.name = String(name.prefix(4096))
        vertex.started = BuildHistory.now()
        func record(_ event: Bk_Vertex) {
            condition.lock()
            if !job.finished {
                if event.cached { job.history.cached += 1 }
                if event.hasCompleted { job.history.done += 1 } else { job.history.total += 1 }
                job.events.append(Bk_Progress.with { $0.vertices = [event] })
            }
            condition.broadcast()
            condition.unlock()
        }
        record(vertex)
        let digest = vertex.digest
        return BuildStep(
            write: { [self] stream, data in
                condition.lock()
                defer { condition.unlock() }
                // A disconnected or absent Status reader must not block the guest.
                guard !job.finished, job.logBytes < 4 << 20 else { return }
                let log = Bk_VertexLog.with {
                    $0.vertex = digest
                    $0.timestamp = BuildHistory.now()
                    $0.stream = Int64(stream)
                    $0.msg = data
                }
                job.logBytes += data.count
                job.events.append(Bk_Progress.with { $0.logs = [log] })
                condition.broadcast()
            },
            finish: { cached in
                vertex.cached = cached
                vertex.completed = BuildHistory.now()
                record(vertex)
            })
    }

    func handle(_ path: String, _ build: String, _ bytes: Data, _ channel: Channel) throws {
        func send(_ value: some SwiftProtobuf.Message) throws {
            try channel.writeAndFlush(BuildRPC.packet(value.serializedData())).wait()
        }
        func empty() throws { try channel.writeAndFlush(BuildRPC.packet(Data())).wait() }
        if ProcessInfo.processInfo.environment["DOCKLESS_API_LOG"] != nil { warn("dockless RPC: \(path)") }
        let control = "/moby.buildkit.v1.Control/"
        let gateway = "/moby.buildkit.v1.frontend.LLBBridge/"
        switch path {
        case "/containerd.services.content.v1.Content/Read":
            let request = try Bk_ContentRead(serializedBytes: bytes)
            let data = try BuildHistory.content(request)
            try send(
                Bk_ContentChunk.with {
                    $0.offset = request.offset
                    $0.data = data
                })
        case "/containerd.services.content.v1.Content/Info":
            let request = try Bk_ContentRead(serializedBytes: bytes)
            let data = try BuildHistory.content(request)
            try send(
                Bk_ContentInfo.with {
                    $0.info.digest = request.digest
                    $0.info.size = Int64(data.count)
                })
        case control + "DiskUsage":
            try send(Self.diskUsage())
        case control + "Prune":
            let prune = try LLBMessage(bytes)
            try prune.check([1], [2])
            guard (0...1).contains(prune.int(2)), prune.all(1).allSatisfy(\.isEmpty) else { throw Failure("only unfiltered prune is supported") }
            for record in Self.prune(all: prune.int(2) == 1) { try send(record) }
        case control + "ListWorkers":
            try send(Bk_Workers.with { $0.records = [worker] })
        case control + "Info":
            try send(Bk_Info.with { $0.version = version })
        case control + "Status":
            let id = try Bk_Status(serializedBytes: bytes).ref
            let job = try wait(channel) { jobs[id] }
            while true {
                let batch: [Bk_Progress] = try wait(channel, seconds: 86400) {
                    if job.events.isEmpty { return job.finished ? [] : nil }
                    let batch = job.events
                    job.events.removeAll()
                    job.logBytes = 0
                    return batch
                }
                if batch.isEmpty { break }
                for event in batch { try send(event) }
            }
        case control + "Solve":
            let request = try Bk_Solve(serializedBytes: bytes)
            guard !request.ref.isEmpty else { throw Failure("missing build ref") }
            guard !request.proxyNetwork else { throw Failure("build network proxy unsupported") }
            guard request.policy.isEmpty, request.policySession.isEmpty || request.policySession == request.session else { throw Failure("unsupported source policy") }
            let job = Job(request)
            condition.lock()
            if jobs[request.ref] != nil {
                condition.unlock()
                throw Failure("duplicate build ref")
            }
            jobs[request.ref] = job
            condition.broadcast()
            condition.unlock()
            var architectures: [String] = []
            var success = false
            var response: [String: String] = [:]
            defer {
                condition.lock()
                job.finished = true
                job.pending.removeAll()
                job.result = nil
                job.history.completed = BuildHistory.now()
                job.history.response = response
                if !success {
                    job.history.error.code = 13
                    job.history.error.message = "Build failed"
                }
                let history = job.history
                condition.broadcast()
                condition.unlock()
                if !request.internalBuild {
                    do { try BuildHistory.save(history, architectures: architectures) } catch { warn("could not save build history: \(error)") }
                }
                DispatchQueue.global().asyncAfter(deadline: .now() + 30) { [self] in
                    condition.lock()
                    jobs.removeValue(forKey: request.ref)
                    condition.unlock()
                }
            }
            let output: Output?
            if request.frontend.isEmpty && request.definition.isEmpty {
                output = try wait(channel, seconds: 86400) { job.result }.get()
            } else {
                output = try execute(job, request.frontend, request.options, request.definition, request.inputs, channel)
            }
            guard let output = try output?.resolved() else {
                success = true
                try empty()
                return
            }
            if output.id.isEmpty {
                success = true
                try send(Bk_Response.with { $0.values = output.metadata.mapValues { String(decoding: $0, as: UTF8.self) } })
                return
            }
            architectures = Array(output.images.keys)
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
                let mux = try wait(channel) { sessions[request.session] }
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
                        let mux = try wait(channel) { sessions[request.session] }
                        for name in names { try RegistryPush(String(name)).push(image, using: mux) }
                    }
                }
                if archive || exporter.kind == "local" || exporter.kind == "tar" {
                    let mux = try wait(channel) { sessions[request.session] }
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
                let mux = try wait(channel) { sessions[request.session] }
                if let descriptor = try job.cache.export(entry, images: output.images, session: mux) {
                    response["cache.manifest"] = descriptor
                }
            }
            success = true
            try send(Bk_Response.with { $0.values = response })
        case gateway + "Ping":
            func caps(_ names: [String]) -> [Bk_Cap] {
                names.map { name in
                    Bk_Cap.with {
                        $0.id = name
                        $0.enabled = true
                    }
                }
            }
            try send(
                Bk_Pong.with {
                    $0.frontend = caps([
                        "solve.base", "return", "returnmap", "proto.refarray", "reference.output", "gateway.evaluate", "gateway.solve.metadata", "frontend.inputs", "statfile",
                        "readfile",
                        "resolveimage",
                    ])
                    $0.llb = caps(DockerfileFrontend.llbCaps + ["exporter.image.attestations", "source.policy.session"])
                    $0.workers = [worker]
                })
        case gateway + "ReadFile", gateway + "StatFile":
            let job = try wait(channel) { jobs[build] }
            let request = try Bk_Read(serializedBytes: bytes)
            condition.lock()
            let source = job.roots[request.ref]
            let pending = job.pending[request.ref]
            condition.unlock()
            let root: String
            if let source {
                root = source
            } else if let pending, !pending.id.isEmpty {
                root = try job.sources.snapshot(pending.resolved().id)
            } else {
                throw Failure("unknown source reference")
            }
            if path.hasSuffix("/ReadFile") {
                try send(BuildSources.read(request, from: root))
            } else {
                try send(BuildSources.statFile(request, from: root))
            }
        case gateway + "ResolveImageConfig":
            let request = try Bk_Resolve(serializedBytes: bytes)
            guard request.platform.os.isEmpty || request.platform.os == "linux" else { throw Failure("unsupported image OS") }
            let target = request.platform.arch.isEmpty ? "arm64" : request.platform.arch
            condition.lock()
            let job = jobs[build]
            condition.unlock()
            guard request.policies.isEmpty else { throw Failure("inline source policies unsupported") }
            if request.resolver != 0 {
                guard let job else { throw Failure("unknown build for OCI layout") }
                let mux = try wait(channel) { sessions[job.request.session] }
                let policy = job.request.policySession.isEmpty ? nil : SourcePolicy(session: mux, sources: job.sources)
                try send(OCIInput.resolve(request, platform: target, session: mux, policy: policy))
                return
            }
            var checked: String?
            if let job, !job.request.policySession.isEmpty {
                let session = try wait(channel) { sessions[job.request.policySession] }
                checked = try SourcePolicy(session: session, sources: job.sources).checkImage(request.ref, arch: target)
            }
            let dir = try checked.map { Store.home + "/i/" + $0 } ?? Registry.image(request.ref, arch: target)
            try send(
                Bk_Image.with {
                    $0.ref = request.ref
                    $0.config = try Data(contentsOf: URL(fileURLWithPath: dir + "/config.json"))
                })
        case gateway + "Solve":
            let job = try wait(channel) { jobs[build] }
            let req = try Bk_GatewaySolve(serializedBytes: bytes)
            do {
                if !req.cacheImports.isEmpty {
                    try job.cache.load(req.cacheImports, session: wait(channel) { sessions[job.request.session] }) { [self] in warning(job, $0) }
                }
                guard req.policies.isEmpty else { throw Failure("inline policies unsupported") }
                if !req.definition.isEmpty, let source = try LLBGraph(req.definition).gitSource {
                    let session = try wait(channel) { sessions[job.request.session] }
                    if !job.request.policySession.isEmpty {
                        try SourcePolicy(session: session, sources: job.sources).check(LLBGraph(req.definition), arch: "arm64")
                    }
                    let step = start(job, "[internal] load Git source")
                    defer { step() }
                    let path = try job.sources.resolve(source, session: session)
                    if try source.all(2).contains(where: { raw in
                        let pair = try LLBMessage(raw)
                        return try pair.text(1) == "git.advice" && pair.text(2) == "true"
                    }) {
                        step.write(2, Data("Checked out the requested Git commit in detached HEAD state.\n".utf8))
                    }
                    let ref = UUID().uuidString
                    condition.lock()
                    job.roots[ref] = path
                    condition.unlock()
                    try send(
                        Bk_GatewayResponse.with {
                            if req.allowArray {
                                $0.result.ref.id = ref
                                $0.result.ref.definition = req.definition
                            } else if req.allowResult {
                                $0.result.legacy = ref
                            } else {
                                $0.ref = ref
                            }
                        })
                    return
                }
                let output = try execute(job, req.frontend, req.options, req.definition, req.inputs, channel, lazy: !req.evaluate)
                let id = output.id
                condition.lock()
                job.pending[id] = output
                condition.unlock()
                var answer = Bk_GatewayResponse()
                answer.result.metadata = output.metadata
                if req.allowArray && !id.isEmpty {
                    answer.result.ref.id = id
                    answer.result.ref.definition = output.definition
                } else if req.allowResult {
                    answer.result.legacy = id
                } else {
                    answer.ref = id
                }
                try send(answer)
            } catch {
                condition.lock()
                job.result = .failure(error)
                condition.broadcast()
                condition.unlock()
                throw error
            }
        case gateway + "Return":
            let result = try Bk_Return(serializedBytes: bytes)
            do {
                let job = try wait(channel) { jobs[build] }
                condition.lock()
                if job.result == nil {
                    let id = result.result.hasRef ? result.result.ref.id : result.result.legacy
                    if !result.error.isEmpty {
                        job.result = .failure(Failure((try? LLBMessage(result.error).text(2)) ?? "BuildKit frontend returned an error"))
                    } else if id.isEmpty {
                        job.result = .success(Output(id: "", names: [], images: [:], metadata: result.result.metadata))
                    } else if let output = job.pending[id] {
                        job.result = .success(output)
                    } else {
                        job.result = .failure(Failure("unknown BuildKit result"))
                    }
                }
                condition.broadcast()
                condition.unlock()
            }
            try empty()
        case control + "ListenBuildHistory":
            let query = try Bk_HistoryQuery(serializedBytes: bytes)
            condition.lock()
            let active = jobs.values.filter { !$0.finished && !$0.request.internalBuild }.map { $0.history }
            condition.unlock()
            for record in try BuildHistory.list(query, active: active) {
                try send(
                    Bk_HistoryEvent.with {
                        $0.kind = record.hasCompleted ? 1 : 0
                        $0.record = record
                    })
            }
        case control + "UpdateBuildHistory":
            try BuildHistory.update(Bk_HistoryUpdate(serializedBytes: bytes))
            try empty()
        case gateway + "Evaluate":
            let job = try wait(channel) { jobs[build] }
            let ref = try Bk_Ref(serializedBytes: bytes).id
            condition.lock()
            let pending = job.pending[ref]
            let known = pending != nil || job.roots[ref] != nil
            condition.unlock()
            guard known else { throw Failure("unknown build reference") }
            _ = try pending?.resolved()
            try empty()
        case gateway + "Inputs": try empty()
        default: throw Failure("unimplemented RPC \(path)")
        }
    }

    private static func exporters(_ req: Bk_Solve) throws -> [Bk_Exporter] {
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

    private func execute(_ job: Job, _ frontend: String, _ opts: [String: String], _ definition: Data, _ inputs: [String: Data], _ channel: Channel, lazy: Bool = false) throws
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
        let mux = try wait(channel) { sessions[req.session] }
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
        var names: [String] = []
        for exporter in try Self.exporters(req) where ["image", "moby"].contains(exporter.kind) {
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
            try Self.exporters(req).contains(where: { $0.attrs.keys.contains { $0.hasPrefix("annotation-index.") } })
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
                    try Self.exporters(req).allSatisfy({ $0.kind == "cacheonly" })
                else { throw Failure("unsupported build platform \(platform)") }
                arch = "arm64"
            }
            if definition.isEmpty {
                let fe = DockerfileFrontend(context: context, dockerfile: df, options: options, arch: arch, session: mux)
                fe.capture = maximum
                fe.deferResult = lazy && inputs["context"] == nil && !(opts["platform"] ?? "").contains(",") && opts["requestid"] == nil
                fe.cache = job.cache
                fe.policy = policy
                fe.sources = job.sources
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
                        condition.lock()
                        let parent = jobs.values.compactMap { $0.pending[link] }.first
                        condition.unlock()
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
                fe.progress = { [self] in start(job, $0) }
                fe.warning = { [self] in warning(job, $0) }
                let image = try fe.run()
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
                    return Output(id: image, names: names, images: [arch: image], metadata: metadata, definition: fe.definition, evaluation: evaluation)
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
                let graph = try LLBGraph(definition)
                builder.checkedImages = try policy?.check(graph, arch: arch) ?? [:]
                let (output, id) = try builder.solve(graph, noCache: opts["no-cache"] != nil)
                images[output] = id
            }
        }
        guard let id = images["arm64"] ?? images.values.first else { throw Failure("missing build image") }
        return Output(id: id, names: names, images: images, metadata: resultMetadata, definition: resultDefinition)
    }
}
