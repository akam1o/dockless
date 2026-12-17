import Darwin
import Foundation
import NIOCore
import NIOHTTP2
import SwiftProtobuf

// BuildKit's session runs in reverse: the daemon calls FileSync on the client.
// Defer symlinks until every regular file is closed. A stat never creates a
// path through a link in the receiving directory.
final class FileSync: ChannelInboundHandler {
    typealias InboundIn = HTTP2Frame.FramePayload
    private let root: String
    private let done: EventLoopPromise<Void>
    private var next: UInt32 = 0
    private var files: [UInt32: (String, Int64)] = [:]
    private var links: [(String, String)] = []
    private var times: [(String, Int64)] = []  // each entry's modification time (ns), as the client's stat gave it
    private var input = RPCBuffer()
    private var listed = false, sentFinish = false, finished = false

    init(_ root: String, _ done: EventLoopPromise<Void>) {
        self.root = root
        self.done = done
    }

    // BuildKit encodes the entire repeated field if any pattern needs escaping.
    private static func patterns(_ key: String, _ values: [String]) -> [(String, String)] {
        if values.allSatisfy({ $0.utf8.allSatisfy { (32...126).contains($0) } }) {
            return values.map { (key, $0) }
        }
        let allowed = CharacterSet(charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~")
        return [(key + "-encoded", "1")] + values.map { (key, $0.addingPercentEncoding(withAllowedCharacters: allowed)!) }
    }

    static func receive(_ mux: BuildStream, name: String, into root: String, include: [String] = [], exclude: [String] = []) throws {
        try FileManager.default.createDirectory(atPath: root, withIntermediateDirectories: false)
        let done = BuildRPC.group.next().makePromise(of: Void.self)
        let stream = try mux.createStreamChannel { ch in
            ch.eventLoop.makeCompletedFuture { try ch.pipeline.syncOperations.addHandler(FileSync(root, done)) }
        }.wait()
        defer { stream.close(promise: nil) }
        let timeout = stream.eventLoop.scheduleTask(in: .minutes(5)) { stream.close(promise: nil) }
        defer { timeout.cancel() }
        try stream.writeAndFlush(
            BuildRPC.headers(
                [
                    (":method", "POST"), (":scheme", "http"), (":path", "/moby.filesync.v1.FileSync/DiffCopy"),
                    (":authority", "localhost"), ("content-type", "application/grpc"), ("te", "trailers"), ("dir-name", name),
                ] + patterns("include-patterns", include) + patterns("exclude-patterns", exclude))
        ).wait()
        try done.futureResult.wait()
    }

    func channelInactive(context: ChannelHandlerContext) {
        if !finished {
            finished = true
            done.fail(Failure("filesync: disconnected"))
        }
    }
    func channelRead(context: ChannelHandlerContext, data: NIOAny) {
        guard !finished else { return }
        do {
            switch unwrapInboundIn(data) {
            case .headers(let headers):
                if let code = headers.headers.first(name: "grpc-status"), code != "0" {
                    throw Failure("filesync: " + (headers.headers.first(name: "grpc-message") ?? code))
                }
            case .data(let frame):
                var buffer = input
                try buffer.read(frame) { try self.accept(Bk_Packet(serializedBytes: $0), context.channel) }
                input = buffer
            default: break
            }
        } catch {
            if !finished {
                finished = true
                done.fail(error)
            }
        }
    }
    private func accept(_ packet: Bk_Packet, _ ch: Channel) throws {
        guard !finished else { return }
        switch packet.kind {
        case 0:
            guard !listed else { throw Failure("filesync: extra stat") }
            if !packet.hasStat {
                listed = true
                break
            }
            let stat = packet.stat
            guard !stat.path.isEmpty, !stat.path.utf8.contains(0), !stat.path.hasPrefix("/"),
                !stat.path.split(separator: "/", omittingEmptySubsequences: false).contains(where: { $0 == "" || $0 == "." || $0 == ".." }),
                next < 1_000_000
            else { throw Failure("filesync: invalid path or too many files") }
            let path = root + "/" + stat.path
            let mode = mode_t(stat.mode & 0o777)
            times.append((path, stat.modTime))
            func preserveMode() throws {
                guard GuestMetadata.setMode(path, mode) else {
                    throw Failure("filesync: recording mode")
                }
            }
            switch stat.mode & 0x8F28_0000 {
            case 1 << 31:
                guard mkdir(path, mode | 0o700) == 0 else { throw Failure("filesync: mkdir \(stat.path)") }
                if mode & 0o700 != 0o700 { try preserveMode() }
            case 1 << 27:
                guard !stat.link.utf8.contains(0) else { throw Failure("filesync: invalid link") }
                links.append((path, stat.link))
            case 0:
                guard stat.size >= 0 else { throw Failure("filesync: invalid size") }
                let fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0o600)
                guard fd >= 0 else { throw Failure("filesync: create \(stat.path)") }
                close(fd)
                guard chmod(path, mode | 0o600) == 0 else { throw Failure("filesync: chmod") }
                if mode & 0o600 != 0o600 { try preserveMode() }
                files[next] = (path, stat.size)
                let request = Bk_Packet.with {
                    $0.kind = 1
                    $0.id = next
                }
                ch.writeAndFlush(BuildRPC.packet(try request.serializedData()), promise: nil)
            default: throw Failure("filesync: unsupported file type")
            }
            next += 1
        case 2:
            guard let (path, left) = files[packet.id], packet.data.count <= left else { throw Failure("filesync: invalid data") }
            if packet.data.isEmpty {
                guard left == 0 else { throw Failure("filesync: short file") }
                files.removeValue(forKey: packet.id)
            } else {
                let fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW)
                guard fd >= 0 else { throw Failure("filesync: cannot append") }
                let h = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
                try h.write(contentsOf: packet.data)
                try h.close()
                files[packet.id] = (path, left - Int64(packet.data.count))
            }
        case 3:
            guard sentFinish else { throw Failure("filesync: early finish") }
            for (path, target) in links {
                guard symlink(target, path) == 0 else { throw Failure("filesync: symlink") }
            }
            // the client's times, as BuildKit's receiver keeps them (COPY gives them on); last, and the
            // deepest first, so making an entry never moves its directory's time again
            for (path, ns) in times.reversed() {
                let t = timespec(tv_sec: Int(ns / 1_000_000_000), tv_nsec: Int(ns % 1_000_000_000))
                let ts = [t, t]
                guard utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) == 0 else { throw Failure("filesync: times of \(path)") }
            }
            finished = true
            done.succeed(())
        case 4: throw Failure("filesync: " + String(decoding: packet.data, as: UTF8.self))
        default: throw Failure("filesync: unexpected packet")
        }
        if listed && files.isEmpty && !sentFinish {
            sentFinish = true
            ch.writeAndFlush(BuildRPC.packet(try Bk_Packet.with { $0.kind = 3 }.serializedData()), promise: nil)
        }
    }
}
