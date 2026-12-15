import Darwin
import Foundation
import NIOCore
import NIOHTTP2
import NIOPosix
import SwiftProtobuf

// Each socket belongs to one RUN and one client-provided SSH ID. The build
// server never opens a host agent or reads key files.
final class SSHMount: @unchecked Sendable {
    private let directory = "/private/tmp/dkl-ssh-" + UUID().uuidString
    var path: String { directory + "/agent" }
    private let lock = NSLock()
    private var listener: Channel?
    private var clients = [ObjectIdentifier: Channel]()
    private var stopped = false

    static func open(_ mount: Build.Mount, session: BuildStream) throws -> SSHMount? {
        let id = mount.id.isEmpty ? "default" : mount.id
        guard id.utf8.allSatisfy({ (33...126).contains($0) }) else { throw Failure("invalid SSH mount ID") }
        let check = Bk_SecretRequest.with { $0.id = id }
        guard try SessionCall.request(session, path: "/moby.sshforward.v1.SSH/CheckAgent", message: check, optionalAgent: !mount.required) != nil else {
            if mount.required { throw Failure("required SSH agent is unavailable") }
            return nil
        }
        let socket = SSHMount()
        guard mkdir(socket.directory, 0o700) == 0 else { throw Failure("cannot create SSH mount directory") }
        do {
            try socket.listen(id, session)
            let mode = String(mount.mode ?? 0o600, radix: 8)
            let owner = "\(mount.uid ?? 0):\(mount.gid ?? 0)"
            guard chmod(socket.path, 0o600) == 0,
                setxattr(socket.path, "dev.tnayuki.dockless.mode", mode, mode.utf8.count, 0, XATTR_NOFOLLOW) == 0,
                setxattr(socket.path, "dev.tnayuki.dockless.owner", owner, owner.utf8.count, 0, XATTR_NOFOLLOW) == 0
            else { throw Failure("cannot set SSH socket attributes") }
            return socket
        } catch {
            socket.stop()
            throw error
        }
    }

    private func listen(_ id: String, _ session: BuildStream) throws {
        listener = try ServerBootstrap(group: BuildRPC.group)
            .childChannelOption(ChannelOptions.autoRead, value: false)
            .childChannelInitializer { [weak self] client in
                guard let self,
                    self.lock.withLock({
                        guard !self.stopped, self.clients.count < 32 else { return false }
                        self.clients[ObjectIdentifier(client)] = client
                        return true
                    })
                else { return client.eventLoop.makeFailedFuture(Failure("SSH mount closed or busy")) }
                client.closeFuture.whenComplete { [weak self] _ in
                    _ = self?.lock.withLock { self?.clients.removeValue(forKey: ObjectIdentifier(client)) }
                }
                return session.createStreamChannel { stream in
                    stream.eventLoop.makeCompletedFuture {
                        try stream.pipeline.syncOperations.addHandler(FromAgent(client))
                    }
                }.hop(to: client.eventLoop).flatMap { stream in
                    client.closeFuture.whenComplete { _ in stream.close(promise: nil) }
                    return client.eventLoop.makeCompletedFuture {
                        try client.pipeline.syncOperations.addHandler(ToAgent(stream))
                    }.flatMap {
                        stream.writeAndFlush(
                            BuildRPC.headers([
                                (":method", "POST"), (":scheme", "http"), (":authority", "localhost"),
                                (":path", "/moby.sshforward.v1.SSH/ForwardAgent"), ("content-type", "application/grpc"),
                                ("te", "trailers"), ("buildkit.ssh.id", id),
                            ])
                        ).hop(to: client.eventLoop)
                    }
                }
            }.bind(unixDomainSocketPath: path).wait()
    }

    func stop() {
        let open = lock.withLock {
            stopped = true
            return Array(clients.values)
        }
        try? listener?.close().wait()
        for client in open { try? client.close().wait() }
        unlink(path)
        unlink(path + ".known_hosts")
        rmdir(directory)
    }
}

private final class ToAgent: ChannelInboundHandler {
    typealias InboundIn = ByteBuffer
    let stream: Channel
    init(_ stream: Channel) { self.stream = stream }

    func channelActive(context: ChannelHandlerContext) {
        context.fireChannelActive()
        context.read()
    }

    func channelRead(context: ChannelHandlerContext, data: NIOAny) {
        let client = context.channel
        let bytes = unwrapInboundIn(data)
        do {
            let message = try Bk_Content.with { $0.data = Data(bytes.readableBytesView) }.serializedData()
            stream.writeAndFlush(BuildRPC.packet(message)).whenComplete { result in
                if case .success = result { client.read() } else { client.close(promise: nil) }
            }
        } catch { client.close(promise: nil) }
    }
}

private final class FromAgent: ChannelInboundHandler {
    typealias InboundIn = HTTP2Frame.FramePayload
    let client: Channel
    var parser = RPCBuffer()
    init(_ client: Channel) { self.client = client }

    func channelInactive(context: ChannelHandlerContext) { client.close(promise: nil) }
    func channelRead(context: ChannelHandlerContext, data: NIOAny) {
        do {
            switch unwrapInboundIn(data) {
            case .data(let frame):
                try parser.read(frame) { data in
                    let bytes = try Bk_Content(serializedBytes: data).data
                    guard client.isWritable else { throw Failure("SSH client is not reading") }
                    client.writeAndFlush(ByteBuffer(bytes: bytes), promise: nil)
                }
                if frame.endStream { client.close(promise: nil) }
            case .headers(let headers) where headers.endStream: client.close(promise: nil)
            default: break
            }
        } catch { client.close(promise: nil) }
    }
}
