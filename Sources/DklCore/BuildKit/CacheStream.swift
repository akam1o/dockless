import Foundation
import NIOCore
import NIOHTTP2
import SwiftProtobuf

// The "local" directory belongs to the Buildx client. Only the session
// content service may interpret the store ID as a filesystem path.
final class CacheStream: ChannelInboundHandler, @unchecked Sendable {
    typealias InboundIn = HTTP2Frame.FramePayload
    private var parser = RPCBuffer()
    private var offset: Int64 = 0
    private let file: FileHandle?
    private let limit: Int64
    private var pending: EventLoopPromise<Void>?

    init(file: FileHandle?, limit: Int64, promise: EventLoopPromise<Void>) {
        self.file = file
        self.limit = limit
        self.pending = promise
    }

    func channelInactive(context: ChannelHandlerContext) {
        pending?.fail(Failure("cache session disconnected"))
        pending = nil
    }

    func channelRead(context: ChannelHandlerContext, data: NIOAny) {
        guard let promise = pending else { return }
        do {
            switch unwrapInboundIn(data) {
            case .headers(let frame):
                guard let status = frame.headers.first(name: "grpc-status") else { return }
                // A concurrent writer may already have committed the same digest.
                guard status == "0" || (file == nil && status == "6") else { throw Failure("cache transfer: gRPC status " + status) }
                pending = nil
                promise.succeed(())
            case .data(let frame):
                try parser.read(frame) { bytes in
                    guard let file else { return }
                    let chunk = try Bk_ContentChunk(serializedBytes: bytes)
                    guard chunk.offset == offset, chunk.data.count <= limit - offset else { throw Failure("invalid cache content range") }
                    try file.write(contentsOf: chunk.data)
                    offset += Int64(chunk.data.count)
                }
            default: break
            }
        } catch {
            pending = nil
            promise.fail(error)
        }
    }

    static func transfer(_ mux: BuildStream, store: String, digest: String, file: URL, size: Int64, upload: Bool, oci: Bool = false, exporting: Bool = false) throws {
        guard Store.validDigest(digest), !store.isEmpty, store.utf8.allSatisfy({ (32...126).contains($0) }) else { throw Failure("invalid cache content request") }
        if !upload { try Data().write(to: file, options: .withoutOverwriting) }
        let handle = try upload ? FileHandle(forReadingFrom: file) : FileHandle(forWritingTo: file)
        defer { try? handle.close() }
        let promise = BuildRPC.group.next().makePromise(of: Void.self)
        let handler = CacheStream(file: upload ? nil : handle, limit: size, promise: promise)
        let stream = try mux.createStreamChannel { channel in
            channel.eventLoop.makeCompletedFuture { try channel.pipeline.syncOperations.addHandler(handler) }
        }.wait()
        let timeout = stream.eventLoop.scheduleTask(in: .minutes(5)) { stream.close(promise: nil) }
        defer {
            timeout.cancel()
            stream.close(promise: nil)
        }
        let path = "/containerd.services.content.v1.Content/" + (upload ? "Write" : "Read")
        try stream.writeAndFlush(
            BuildRPC.headers([
                (":method", "POST"), (":scheme", "http"), (":path", path), (":authority", "localhost"),
                ("content-type", "application/grpc"), ("te", "trailers"), ("buildkit-attachable-store-id", exporting ? "export" : (oci ? "oci:" : "local:") + store),
            ])
        ).wait()
        if upload {
            let ref = "dockless-" + UUID().uuidString
            var offset: Int64 = 0
            repeat {
                let bytes = try handle.read(upToCount: 256 << 10) ?? Data()
                let end = offset + Int64(bytes.count)
                guard end <= size, end == size || !bytes.isEmpty else { throw Failure("cache blob size changed") }
                let msg = Bk_ContentWrite.with {
                    $0.ref = ref
                    $0.expected = digest
                    $0.action = end == size ? 2 : 1
                    $0.total = size
                    $0.offset = offset
                    $0.data = bytes
                }
                try stream.writeAndFlush(BuildRPC.packet(msg.serializedData(), end: end == size)).wait()
                offset = end
            } while offset < size
        } else {
            let msg = Bk_ContentRead.with { $0.digest = digest }
            try stream.writeAndFlush(BuildRPC.packet(msg.serializedData(), end: true)).wait()
        }
        try promise.futureResult.wait()
    }
}
