import Foundation
import NIOCore
import SwiftProtobuf

extension BuildCoordinator {
    static let gateway = "/moby.buildkit.v1.frontend.LLBBridge/"

    func handleGateway(_ path: String, _ build: String, _ bytes: Data, _ reply: Reply) throws {
        let channel = reply.channel
        let gateway = Self.gateway
        switch path {
        case gateway + "Ping":
            func caps(_ names: [String]) -> [Bk_Cap] {
                names.map { name in
                    Bk_Cap.with {
                        $0.id = name
                        $0.enabled = true
                    }
                }
            }
            try reply.send(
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
            try readFile(build, request: Bk_Read(serializedBytes: bytes), stat: path.hasSuffix("/StatFile"), reply: reply)
        case gateway + "ResolveImageConfig":
            try resolveImage(build, request: Bk_Resolve(serializedBytes: bytes), reply: reply)
        case gateway + "Solve":
            let job = try waitForJob(build, channel)
            try gatewaySolve(job, request: Bk_GatewaySolve(serializedBytes: bytes), reply: reply)
        case gateway + "Return":
            let result = try Bk_Return(serializedBytes: bytes)
            let job = try waitForJob(build, channel)
            receiveResult(job, result)
            try reply.empty()
        case gateway + "Evaluate":
            let job = try waitForJob(build, channel)
            let ref = try Bk_Ref(serializedBytes: bytes).id
            condition.lock()
            let pending = job.pending[ref]
            let known = pending != nil || job.roots[ref] != nil
            condition.unlock()
            guard known else { throw Failure("unknown build reference") }
            _ = try pending?.resolved()
            try reply.empty()
        case gateway + "Inputs": try reply.empty()
        default: throw Failure("unimplemented RPC \(path)")
        }
    }

    private func readFile(_ build: String, request: Bk_Read, stat: Bool, reply: Reply) throws {
        let job = try waitForJob(build, reply.channel)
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
        if stat {
            try reply.send(BuildSources.statFile(request, from: root))
        } else {
            try reply.send(BuildSources.read(request, from: root))
        }
    }

    private func resolveImage(_ build: String, request: Bk_Resolve, reply: Reply) throws {
        let channel = reply.channel
        guard request.platform.os.isEmpty || request.platform.os == "linux" else { throw Failure("unsupported image OS") }
        let target = request.platform.arch.isEmpty ? "arm64" : request.platform.arch
        let job = currentJob(build)
        guard request.policies.isEmpty else { throw Failure("inline source policies unsupported") }
        if request.resolver != 0 {
            guard let job else { throw Failure("unknown build for OCI layout") }
            let mux = try waitForSession(job.request.session, channel)
            let policy = job.request.policySession.isEmpty ? nil : SourcePolicy(session: mux, sources: job.sources)
            try reply.send(OCIInput.resolve(request, platform: target, session: mux, policy: policy))
            return
        }
        var checked: String?
        if let job, !job.request.policySession.isEmpty {
            let session = try waitForSession(job.request.policySession, channel)
            checked = try SourcePolicy(session: session, sources: job.sources).checkImage(request.ref, arch: target)
        }
        let dir = try checked.map { Store.home + "/i/" + $0 } ?? Registry.image(request.ref, arch: target)
        try reply.send(
            Bk_Image.with {
                $0.ref = request.ref
                $0.config = try Data(contentsOf: URL(fileURLWithPath: dir + "/config.json"))
            })
    }

    private func gatewaySolve(_ job: Job, request req: Bk_GatewaySolve, reply: Reply) throws {
        let channel = reply.channel
        do {
            if !req.cacheImports.isEmpty {
                try job.cache.load(req.cacheImports, session: waitForSession(job.request.session, channel)) { [self] in warning(job, $0) }
            }
            guard req.policies.isEmpty else { throw Failure("inline policies unsupported") }
            if !req.definition.isEmpty, let source = try LLBGraph(req.definition).gitSource {
                let session = try waitForSession(job.request.session, channel)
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
                try reply.send(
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
            // (a client's own LLB with no frontend, as buildctl sends it: BuildKit's exporter's image of it)
            let output = try execute(
                job, req.frontend, req.options, req.definition, req.inputs, channel, lazy: !req.evaluate, raw: req.frontend.isEmpty && !req.definition.isEmpty)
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
            try reply.send(answer)
        } catch {
            condition.lock()
            job.result = .failure(error)
            condition.broadcast()
            condition.unlock()
            throw error
        }
    }

    private func receiveResult(_ job: Job, _ result: Bk_Return) {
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
}
