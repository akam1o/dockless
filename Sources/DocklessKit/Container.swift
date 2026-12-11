// A container for an app: its root (a directory, or a directory over an image of layers), its first
// process run by an engine process (Engine.spawn), its stdio, its signals and its end. Without a
// virtual network: what it listens on is the Mac's loopback, its outgoing connections the Mac's.
import CDockless
import Darwin
import Foundation

public struct Configuration: Sendable {
    public struct Mount: Sendable {
        public var host: String  // a directory or a file
        public var guest: String  // absolute
        public var readOnly: Bool
        public init(host: String, guest: String, readOnly: Bool = false) {
            (self.host, self.guest, self.readOnly) = (host, guest, readOnly)
        }
    }
    // (host paths here may be relative: to the caller's directory when the container starts)
    public var root: String  // the container's own files: the whole root, or what it changed over image
    public var image: String?  // an image's top chain (Layers.importLayer's out), under root
    public var command: [String]  // a path inside the root, or a name looked up in the guest's PATH
    public var environment: [String] = []  // K=V; PATH and HOME are given defaults when absent
    public var workingDirectory = "/"
    public var uid = 0  // 0 is root, the Mac user
    public var gid = 0
    public var groups: [Int] = []  // supplementary groups
    public var hostname: String?  // uname's; the Mac's otherwise
    public var mounts: [Mount] = []
    public var tty = false  // a terminal of its own (Container.input and output both the pty)
    public var terminalSize: (rows: Int, columns: Int)?
    public var input = false  // a pipe to its stdin (/dev/null otherwise); with tty, always
    public var amd64Runner: String?  // an amd64 root's x86-64 runner (dkl-amd64)
    public var engine: String?  // the executable that is the engine: Engine.executablePath when nil
    public var extraArguments: [String] = []  // further engine options, before the root

    public init(root: String, image: String? = nil, command: [String]) {
        (self.root, self.image, self.command) = (root, image, command)
    }

    // the engine's arguments after `run` (and the --env-fd and --control-fd spawn adds)
    public var engineArguments: [String] {
        // (no --shared-pids: its pids are its own, its first process pid 1. An exec into it is to come as the
        // engine's own, a process it makes, rather than another engine joining it, as the server's do now.)
        var a: [String] = tty ? ["-t"] : []
        a += ["--ids", "\(uid):\(uid):\(uid):\(gid):\(gid):\(gid)"]
        if !groups.isEmpty { a += ["--groups", groups.map(String.init).joined(separator: ",")] }
        if let hostname { a += ["--hostname", hostname] }
        for m in mounts { a += ["-v", "\(m.host):\(m.guest)" + (m.readOnly ? ":ro" : "")] }
        if let amd64Runner { a += ["--amd64", amd64Runner] }
        if let image { a += ["--lower", image] }
        a += extraArguments
        return a + [root] + command
    }

    // the same with every host path absolute, against the caller's directory: the engine starts in the
    // container's directory, where a relative one would be looked up
    var absolute: Configuration {
        var c = self
        let here = FileManager.default.currentDirectoryPath
        let abs = { (p: String) in p.hasPrefix("/") ? p : "\(here)/\(p)" }
        c.root = abs(c.root)
        c.image = c.image.map(abs)
        c.amd64Runner = c.amd64Runner.map(abs)
        c.engine = abs(c.engine ?? Engine.executablePath)
        for i in c.mounts.indices { c.mounts[i].host = abs(c.mounts[i].host) }
        return c
    }
}

public final class Container: @unchecked Sendable {
    public let pid: pid_t  // the engine's: the container's kernel, its end the container's
    public let input: FileHandle?  // the first process's stdin (the pty with tty)
    public let output: FileHandle  // its stdout (the pty with tty: stdout and stderr both)
    public let error: FileHandle?  // its stderr; nil with tty
    private let control: Int32
    private let end: End

    // The engine's end, apart from the container: the thread waiting for it holds only this, so a container
    // dropped while it runs lets its stdio go (a guest reading stdin sees EOF)
    private final class End: @unchecked Sendable {
        let pid: pid_t
        let done = NSCondition()
        var status: Int32?
        var waiters: [CheckedContinuation<Int32, Never>] = []
        init(_ pid: pid_t) { self.pid = pid }

        func reap() {
            var st: Int32 = 0
            var r: pid_t
            repeat { r = waitpid(pid, &st, 0) } while r < 0 && errno == EINTR
            done.lock()
            // -1: reaped by another (SIGCHLD ignored, or a reaper of the app's), its status not ours to have
            let s = r != pid ? -1 : (st & 0x7f) == 0 ? (st >> 8) & 0xff : 128 + (st & 0x7f)
            status = s
            let ws = waiters
            waiters = []
            done.broadcast()
            done.unlock()
            for w in ws { w.resume(returning: s) }
        }

        func wait() -> Int32 {
            done.lock()
            defer { done.unlock() }
            while status == nil { done.wait() }
            return status!
        }

        // resumed by reap, or at once when it has been: no thread of its own waits
        func wait(_ k: CheckedContinuation<Int32, Never>) {
            done.lock()
            if let s = status {
                done.unlock()
                k.resume(returning: s)
            } else {
                waiters.append(k)
                done.unlock()
            }
        }
    }

    private init(_ p: Engine.Process, tty: Bool) {
        pid = p.pid
        control = p.control
        end = End(p.pid)
        if tty {
            let pty = FileHandle(fileDescriptor: p.stdin, closeOnDealloc: true)
            (input, output, error) = (pty, pty, nil)
        } else {
            input = p.stdin >= 0 ? FileHandle(fileDescriptor: p.stdin, closeOnDealloc: true) : nil
            output = FileHandle(fileDescriptor: p.output[0].fd, closeOnDealloc: true)
            error = FileHandle(fileDescriptor: p.output[1].fd, closeOnDealloc: true)
        }
    }
    deinit { if control >= 0 { close(control) } }

    // The container's first process started; throws when the engine cannot be (the guest's command not
    // found is its exit status, 127, as a shell's). The engine is this process's child, reaped here: an
    // app that ignores SIGCHLD, or reaps every child itself, gets -1 for its status.
    public static func start(_ given: Configuration) throws -> Container {
        // an engine started in an app's sandbox keeps it, and cannot put on the container's own profile
        if dkl_sandboxed() != 0 { throw DocklessError("the app is sandboxed: its engines would have its reach, not their containers'") }
        let c = given.absolute
        // the engine reads HOST:GUEST[:ro]: a colon in either would move the mount, or drop :ro
        // (a NUL would end the argument there, :ro with it)
        for m in c.mounts where [m.host, m.guest].contains(where: { $0.contains(":") || $0.contains("\0") }) {
            throw DocklessError("mount \(m.host) at \(m.guest): a path with a colon or a NUL")
        }
        for p in [c.root, c.image ?? "", c.engine!, c.amd64Runner ?? "", c.workingDirectory] + c.command where p.contains("\0") {
            throw DocklessError("\(p): a NUL in it")
        }
        // the descriptors spawn hands the engine are its own to name: another --env-fd or --control-fd would
        // have the engine read its environment, or take signals, from elsewhere (signal() writing to nothing)
        // (nor a terminal: tty, which spawn sets up the descriptors for)
        let reserved: Set = ["--env-fd", "--control-fd", "-t", "--tty", "-it", "-ti"]
        for a in c.extraArguments where reserved.contains(a) {
            throw DocklessError("\(a): spawn's own, not an extra argument")
        }
        let cwd = try Engine.workingDirectory(c.workingDirectory, root: c.root, image: c.image)
        let p = try Engine.spawn(
            c.engineArguments, environment: c.environment, directory: cwd, tty: c.tty, stdin: c.input, size: c.terminalSize,
            control: true, executable: c.engine!, hostEnvironment: engineEnvironment())
        let ctr = Container(p, tty: c.tty)
        let end = ctr.end
        Thread.detachNewThread { end.reap() }
        return ctr
    }

    // this process's environment for the engine, less what would loosen its sandbox (dockless's debugging
    // switches: the container's isolation is not to hang on what the app happened to inherit)
    static func engineEnvironment(_ env: [String: String] = ProcessInfo.processInfo.environment) -> [String] {
        let loosening: Set = ["DOCKLESS_NO_SANDBOX", "DOCKLESS_SANDBOX_EXTRA", "DOCKLESS_SANDBOX_SELFTEST"]
        return env.filter { !loosening.contains($0.key) }.map { "\($0.key)=\($0.value)" }
    }

    // a Linux signal (its number: SIGTERM 15, SIGKILL 9, real-time ones too) to the first process, as the
    // guest's kill would send it; false once the engine has gone
    @discardableResult
    public func signal(_ linuxSignal: Int32) -> Bool {
        guard control >= 0 else { return false }
        let line = Array("\(linuxSignal)\n".utf8)
        return write(control, line, line.count) == line.count
    }

    // the container ended at once: SIGKILL to its first process through the engine, as docker kill sends it
    // (every process of the container ends with it). Never to the engine's pid, which another process may
    // have by the time it is sent; false once the engine has gone. An engine that no longer answers is the
    // app's to end with pid.
    @discardableResult
    public func kill() -> Bool { signal(9) }

    // its exit status as a shell gives it (128 + N for a signal; -1 when another reaped it); nil while it runs
    public var exitStatus: Int32? {
        end.done.lock()
        defer { end.done.unlock() }
        return end.status
    }

    public func waitUntilExit() -> Int32 { end.wait() }

    public func exited() async -> Int32 {
        let end = self.end
        return await withCheckedContinuation { end.wait($0) }
    }
}
