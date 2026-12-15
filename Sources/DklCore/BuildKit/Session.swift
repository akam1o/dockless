import CryptoKit
import Foundation
import NIOCore
import NIOHTTP2
import SwiftProtobuf

// A unary call over the client's session. gRPC trailers carry the status,
// including NotFound for an optional secret which the client did not supply.
final class SessionCall: ChannelInboundHandler {
    typealias InboundIn = HTTP2Frame.FramePayload
    private var buffer = RPCBuffer()
    private var response: Data?
    private var pending: EventLoopPromise<Data?>?
    private let optionalAgent: Bool
    private var upload: FileHandle?
    private var hash = SHA256()
    private var size = 0
    init(_ promise: EventLoopPromise<Data?>, optionalAgent: Bool) {
        pending = promise
        self.optionalAgent = optionalAgent
    }

    // Buildx maps stdin to a one-shot stream on the client session. Never
    // send the synthetic buildkit-session URL to DNS or a network proxy.
    static func upload(_ mux: BuildStream, path: String, to file: String) throws -> (path: String, digest: String) {
        guard path.hasPrefix("/"), path.dropFirst().allSatisfy({ $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "-") }),
            path.count > 1, path.count < 256, FileManager.default.createFile(atPath: file, contents: nil, attributes: [.posixPermissions: 0o600])
        else { throw Failure("invalid session upload") }
        let handle = try FileHandle(forWritingTo: URL(fileURLWithPath: file))
        defer { try? handle.close() }
        let promise = BuildRPC.group.next().makePromise(of: Data?.self)
        let stream = try mux.createStreamChannel { ch in
            ch.eventLoop.makeCompletedFuture {
                let handler = SessionCall(promise, optionalAgent: false)
                handler.upload = handle
                try ch.pipeline.syncOperations.addHandler(handler)
            }
        }.wait()
        let timeout = stream.eventLoop.scheduleTask(in: .minutes(5)) { stream.close(promise: nil) }
        defer {
            timeout.cancel()
            stream.close(promise: nil)
        }
        try stream.writeAndFlush(
            BuildRPC.headers([
                (":method", "POST"), (":scheme", "http"), (":path", "/moby.upload.v1.Upload/Pull"), (":authority", "localhost"),
                ("content-type", "application/grpc"), ("te", "trailers"), ("urlhost", "buildkit-session"), ("urlpath", path),
            ])
        ).wait()
        guard let digest = try promise.futureResult.wait() else { throw Failure("missing session upload") }
        return (file, "sha256:" + Store.hex(digest))
    }

    static func request(_ mux: BuildStream, path: String, message: some SwiftProtobuf.Message, optionalAgent: Bool = false) throws -> Data? {
        let promise = BuildRPC.group.next().makePromise(of: Data?.self)
        let stream = try mux.createStreamChannel { ch in
            ch.eventLoop.makeCompletedFuture { try ch.pipeline.syncOperations.addHandler(SessionCall(promise, optionalAgent: optionalAgent)) }
        }.wait()
        let timeout = stream.eventLoop.scheduleTask(in: .seconds(30)) { stream.close(promise: nil) }
        defer {
            timeout.cancel()
            stream.close(promise: nil)
        }
        try stream.writeAndFlush(
            BuildRPC.headers([
                (":method", "POST"), (":scheme", "http"), (":path", path), (":authority", "localhost"),
                ("content-type", "application/grpc"), ("te", "trailers"),
            ])
        ).wait()
        try stream.writeAndFlush(BuildRPC.packet(message.serializedData(), end: true)).wait()
        return try promise.futureResult.wait()
    }

    func channelInactive(context: ChannelHandlerContext) {
        pending?.fail(Failure("session disconnected"))
        pending = nil
    }
    func channelRead(context: ChannelHandlerContext, data: NIOAny) {
        guard let promise = pending else { return }
        do {
            switch unwrapInboundIn(data) {
            case .headers(let headers):
                guard let status = headers.headers.first(name: "grpc-status") else { return }
                switch status {
                case "0": promise.succeed(upload == nil ? response : Data(hash.finalize()))
                case "2" where optionalAgent: promise.succeed(nil)
                case "5", "12": promise.succeed(nil)
                default: promise.fail(Failure("BuildKit session: gRPC status \(status)"))
                }
                pending = nil
            case .data(let frame):
                try buffer.read(frame) { data in
                    if let upload {
                        let chunk = try Bk_SecretResponse(serializedBytes: data).data
                        size += chunk.count
                        guard size <= Registry.maxBlob else { throw Failure("session upload too large") }
                        try upload.write(contentsOf: chunk)
                        hash.update(data: chunk)
                        return
                    }
                    guard response == nil else { throw Failure("multiple session replies") }
                    response = data
                }
            default: break
            }
        } catch {
            pending = nil
            promise.fail(error)
        }
    }

    static func secret(_ mux: BuildStream, _ id: String) throws -> Data? {
        let req = Bk_SecretRequest.with { $0.id = id }
        guard let response = try request(mux, path: "/moby.buildkit.secrets.v1.Secrets/GetSecret", message: req) else { return nil }
        return try Bk_SecretResponse(serializedBytes: response).data
    }
}

// Buildx owns the Rego evaluator. Only an explicit ALLOW from the session
// authorizes the source, including sources of cached operations.
struct SourcePolicy {
    let session: BuildStream
    let sources: BuildSources

    func check(_ source: Data, arch: String) throws -> String? {
        let op = try Bk_SourceOp(serializedBytes: source)
        var request = Bk_PolicyRequest.with {
            $0.source.op = source
            $0.platform.os = "linux"
            $0.platform.arch = arch
        }
        var checkedID: String?
        while true {
            guard let bytes = try SessionCall.request(session, path: "/moby.buildkit.v1.sourcepolicy.policysession.PolicyVerifier/CheckPolicy", message: request)
            else { throw Failure("missing policy response") }
            let reply = try Bk_PolicyResponse(serializedBytes: bytes)
            if reply.hasDecision && reply.request.isEmpty {
                if reply.decision.action == 2 { throw Failure("source policy conversion unsupported") }
                guard reply.decision.action == 0 else {
                    let detail = reply.decision.denials.map { $0.message }.joined(separator: ", ")
                    let name = op.identifier.hasPrefix("docker-image://") ? op.identifier : String(op.identifier.prefix { $0 != ":" })
                    throw Failure("source \(String(reflecting: name)) not allowed by policy: action DENY" + (detail.isEmpty ? "" : ": " + detail))
                }
                return checkedID
            }
            guard !reply.hasDecision, checkedID == nil, op.identifier.hasPrefix("docker-image://") else {
                throw Failure("policy requires unsupported source metadata")
            }
            let meta = try LLBMessage(reply.request)
            try meta.check([1, 2, 3, 4, 6])
            guard try Bk_SourceOp(serializedBytes: meta.one(1)) == op,
                try meta.all(2).isEmpty || Bk_Platform(serializedBytes: meta.one(2)) == request.platform
            else { throw Failure("policy metadata source mismatch") }
            let image = try meta.message(6)
            try image.check([], [1])
            let ref = String(op.identifier.dropFirst("docker-image://".count))
            let resolved = try sources.policyImage(ref, arch: arch)
            checkedID = resolved.id
            request.source.image.digest = resolved.digest
            if image.int(1) == 0 {
                request.source.image.config = try Data(contentsOf: URL(fileURLWithPath: resolved.dir + "/config.json"))
            }
        }
    }

    func checkImage(_ ref: String, arch: String) throws -> String? {
        try check(Bk_SourceOp.with { $0.identifier = "docker-image://" + ref }.serializedData(), arch: arch)
    }

    @discardableResult
    func check(_ graph: LLBGraph, arch: String) throws -> [String: String] {
        var checked: [String: String] = [:]
        for vertex in graph.vertices where vertex.kind == 3 {
            let target = try vertex.op.all(10).isEmpty ? arch : vertex.op.message(10).text(1)
            checked[vertex.digest] = try check(vertex.op.one(3), arch: target)
        }
        return checked
    }
}
