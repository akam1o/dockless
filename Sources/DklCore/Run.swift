// Running the engine: this program again, as `dockless run [options] ROOTFS PATH ARGS` (libdockless's
// dkl_main), spawned rather than forked (a pull leaves URLSession's threads behind, and a fork must
// not inherit their locks); and what a container's start needs from its root (its user, its working
// directory, its volumes).
import Darwin
import DocklessKit
import Foundation

public enum Run {
    // The child's fd 3 and its writer, both owned by this spawn.
    static func envPipe(_ fa: inout posix_spawn_file_actions_t?) throws -> (reader: Int32, writer: Int32) {
        var p: [Int32] = [0, 0]
        guard pipe(&p) == 0 else { throw Failure("pipe: \(String(cString: strerror(errno)))") }
        defer { close(p[0]) }
        let r = fcntl(p[0], F_DUPFD_CLOEXEC, 10)
        guard r >= 0, fcntl(p[1], F_SETFD, FD_CLOEXEC) == 0, fcntl(p[1], F_SETNOSIGPIPE, 1) == 0,
            posix_spawn_file_actions_adddup2(&fa, r, 3) == 0
        else {
            if r >= 0 { close(r) }
            close(p[1])
            throw Failure("cannot prepare the environment pipe")
        }
        return (r, p[1])
    }

    // a file of the container's root, as text: the upper over its lower table, or the plain root alone
    static func rootFile(_ rootfs: String, lower: String?, _ path: String) -> String {
        guard let lower else { return (try? String(contentsOfFile: "\(rootfs)\(path)", encoding: .utf8)) ?? "" }
        return Layers.read(lower: lower, upper: rootfs, path)
    }
    // "name", "uid", "name:group" or "uid:gid" against the container's /etc/passwd and /etc/group. A name neither
    // has is an error, as runc's (never root in its place); a uid it has not, that uid with gid 0
    static func lookupUser(_ rootfs: String, _ spec: String, lower: String? = nil) throws -> (uid: Int, gid: Int, home: String?) {
        let parts = spec.split(separator: ":", maxSplits: 1).map(String.init)
        let user = parts.first ?? ""
        let group = parts.count > 1 ? parts[1] : ""
        var uid = 0
        var gid = 0
        var home: String?
        var found = false
        let n = Int(user)  // (a number is a uid, matched by uid only; a name by name, as Docker's runc reads them)
        for line in rootFile(rootfs, lower: lower, "/etc/passwd").split(separator: "\n") {
            let f = line.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
            guard f.count > 2 else { continue }
            if n.map({ Int(f[2]) == $0 }) ?? (f[0] == user) {
                uid = Int(f[2]) ?? 0
                gid = f.count > 3 ? Int(f[3]) ?? 0 : 0
                if f.count > 5 { home = f[5] }
                found = true
                break
            }
        }
        if !found, let n { uid = n }
        if !found && n == nil { throw Failure("unable to find user \(user): no matching entries in passwd file") }
        if !group.isEmpty {
            if let n = Int(group) {
                gid = n
            } else {
                var had = false
                for line in rootFile(rootfs, lower: lower, "/etc/group").split(separator: "\n") {
                    let f = line.split(separator: ":", omittingEmptySubsequences: false)
                    if f.count > 2 && f[0] == group {
                        gid = Int(f[2]) ?? 0
                        had = true
                        break
                    }
                }
                if !had { throw Failure("unable to find group \(group): no matching entries in group file") }
            }
        }
        return (uid, gid, home)
    }
    // Linux's capabilities by number (CAP_CHOWN is 0), as Docker names them for --cap-add and --cap-drop
    static let capNames = [
        "CHOWN", "DAC_OVERRIDE", "DAC_READ_SEARCH", "FOWNER", "FSETID", "KILL", "SETGID", "SETUID", "SETPCAP", "LINUX_IMMUTABLE",
        "NET_BIND_SERVICE", "NET_BROADCAST", "NET_ADMIN", "NET_RAW", "IPC_LOCK", "IPC_OWNER", "SYS_MODULE", "SYS_RAWIO", "SYS_CHROOT",
        "SYS_PTRACE", "SYS_PACCT", "SYS_ADMIN", "SYS_BOOT", "SYS_NICE", "SYS_RESOURCE", "SYS_TIME", "SYS_TTY_CONFIG", "MKNOD", "LEASE",
        "AUDIT_WRITE", "AUDIT_CONTROL", "SETFCAP", "MAC_OVERRIDE", "MAC_ADMIN", "SYSLOG", "WAKE_ALARM", "BLOCK_SUSPEND", "AUDIT_READ",
        "PERFMON", "BPF", "CHECKPOINT_RESTORE",
    ]
    static let capAll: UInt64 = (1 << 41) - 1
    // Docker's default 14: CHOWN, DAC_OVERRIDE, FOWNER, FSETID, KILL, SETGID, SETUID, SETPCAP, NET_BIND_SERVICE,
    // NET_RAW, SYS_CHROOT, MKNOD, AUDIT_WRITE, SETFCAP
    static let capDefault: UInt64 = 0xa804_25fb
    // the bounding set Docker gives a container: every one with --privileged; else, as moby's TweakCapabilities,
    // all but those dropped when ALL is added (every one when ALL is dropped too); otherwise the default (none
    // when ALL is dropped) without those dropped, and those added, an add winning over a drop (a name with or
    // without CAP_, any case)
    static func capabilities(add: [String], drop: [String], privileged: Bool) throws -> UInt64 {
        // (a name none is: Docker's error, as it refuses one)
        func bits(_ names: [String], _ what: String) throws -> UInt64 {
            try names.reduce(0) { m, n in
                var u = n.uppercased()
                if u.hasPrefix("CAP_") { u.removeFirst(4) }
                if u == "ALL" { return m }
                guard let k = capNames.firstIndex(of: u) else { throw Failure("invalid \(what): unknown capability: \"CAP_\(u)\"") }
                return m | UInt64(1) << UInt64(k)
            }
        }
        let addBits = try bits(add, "CapAdd")
        let dropBits = try bits(drop, "CapDrop")
        if privileged { return capAll }
        func all(_ names: [String]) -> Bool { names.contains { $0.uppercased() == "ALL" || $0.uppercased() == "CAP_ALL" } }
        if all(add) { return all(drop) ? capAll : capAll & ~dropBits }
        return (all(drop) ? 0 : capDefault & ~dropBits) | addBits
    }

    // The supplementary groups Docker gives a process run as spec (lookupUser's) whose gid is gid: that gid;
    // unless spec names a group, each group of /etc/group that lists the user's name (from /etc/passwd); then
    // extra's (--group-add: a gid, or a group's name; one none has an error, as runc's). The engine sorts them, as
    // Linux's setgroups does. (A number is a uid, its passwd line found by uid, as lookupUser's.)
    static func userGroups(_ rootfs: String, _ spec: String, gid: Int, extra: [String] = [], lower: String? = nil) throws -> [Int] {
        let parts = spec.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: false).map(String.init)
        var name: String?
        let n = Int(parts[0])
        for line in rootFile(rootfs, lower: lower, "/etc/passwd").split(separator: "\n") {
            let f = line.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
            if f.count > 2 && (n.map { Int(f[2]) == $0 } ?? (f[0] == parts[0])) {
                name = f[0]
                break
            }
        }
        var out = [gid]
        let groups = rootFile(rootfs, lower: lower, "/etc/group").split(separator: "\n").map {
            $0.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
        }
        if parts.count == 1, let name {
            for f in groups where f.count > 3 && f[3].split(separator: ",").contains(Substring(name)) { out.append(Int(f[2]) ?? 0) }
        }
        for g in extra {
            if let n = Int(g) {
                out.append(n)
            } else if let f = groups.first(where: { $0.count > 2 && $0[0] == g }) {
                out.append(Int(f[2]) ?? 0)
            } else {
                throw Failure("unable to find group \(g): no matching entries in group file")
            }
        }
        return out
    }

    // this program, which is also the engine; unit tests stand a script in for it
    nonisolated(unsafe) static var selfOverride: String?
    static var selfPath: String {
        if let o = selfOverride { return o }
        var buf = [CChar](repeating: 0, count: 4096)
        var size = UInt32(buf.count)
        if _NSGetExecutablePath(&buf, &size) == 0, let r = realpath(buf, nil) {
            defer { free(r) }
            return String(cString: r)
        }
        return CommandLine.arguments[0]
    }

    // A shell's exit code, and whether the child died by signal (a failed health probe).
    static func waitChild(_ pid: pid_t, wait: (pid_t, UnsafeMutablePointer<Int32>?, Int32) -> pid_t = waitpid) throws -> (code: Int32, signaled: Bool) {
        var status: Int32 = 0
        while true {
            let r = wait(pid, &status, 0)
            if r == pid { break }
            let e = errno
            if r < 0 && e == EINTR { continue }
            throw Failure("waitpid(\(pid)): \(String(cString: strerror(e)))")
        }
        let sig = status & 0x7f
        return sig == 0 ? ((status >> 8) & 0xff, false) : (128 + sig, true)
    }

    // this program with args, in dir; env goes as `--env-fd 3` (the option is put first), never on the
    // command line, where every process listing would show the values for the container's whole life
    // stdin: false gives the child /dev/null; tty: the terminal is the child's (its settings put back after)
    static func spawnSelf(_ args: [String], env: [String] = [], in dir: String?, ignoreSignals: Bool = false, stdin: Bool = true, tty: Bool = false) throws -> Int32 {
        var fa: posix_spawn_file_actions_t? = nil
        posix_spawn_file_actions_init(&fa)
        defer { posix_spawn_file_actions_destroy(&fa) }
        if let dir { posix_spawn_file_actions_addchdir(&fa, dir) }
        if !stdin { posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0) }
        var saved = termios()
        let restore = tty && tcgetattr(0, &saved) == 0
        defer { if restore { tcsetattr(0, TCSANOW, &saved) } }  // whatever the container left it in, even if dockless was killed
        var attr: posix_spawnattr_t?
        posix_spawnattr_init(&attr)
        defer { posix_spawnattr_destroy(&attr) }
        posix_spawnattr_setflags(&attr, Int16(POSIX_SPAWN_CLOEXEC_DEFAULT))
        for fd: Int32 in (stdin ? 0 : 1)...2 where fcntl(fd, F_GETFD) >= 0 {
            posix_spawn_file_actions_addinherit_np(&fa, fd)
        }
        let pipe = env.isEmpty ? nil : try envPipe(&fa)
        var full = args
        if pipe != nil, let cmd = full.first { full = [cmd, "--env-fd", "3"] + full.dropFirst() }
        let path = selfPath
        let argv = ([path] + full).map { strdup($0) } + [nil]
        defer { argv.forEach { free($0) } }
        var pid: pid_t = 0
        let r = posix_spawn(&pid, path, &fa, &attr, argv, environ)
        if let pipe { close(pipe.reader) }
        if r != 0 {
            if let pipe { close(pipe.writer) }
            throw Failure("cannot start dockless: \(String(cString: strerror(r)))")
        }
        if let pipe { Engine.sendEnvironment(env, to: pipe.writer) }
        if ignoreSignals {  // the container's main process: signals for dockless go to it, and its end ends the container
            signal(SIGINT, SIG_IGN)
            signal(SIGTERM, SIG_IGN)
            signal(SIGQUIT, SIG_IGN)
            if tty { signal(SIGTSTP, SIG_IGN) }  // ^Z is for the container's foreground job
        }
        return try waitChild(pid).code
    }

    // the working directory, inside the container: made component by component, refusing ".." and any
    // symlink on the way, so an image cannot have it created outside the root; its host path
    static func workdir(_ rootfs: String, _ wd: String, lower: String? = nil) throws -> String {
        do { return try Engine.workingDirectory(wd, root: rootfs, image: lower) } catch let e as DocklessError { throw Failure(e.message) }
    }

    static func bindPath(_ src: String, startwd: String) -> String? {
        if src.hasPrefix("~") { return NSHomeDirectory() + src.dropFirst() }
        if src.hasPrefix(".") { return "\(startwd)/\(src)" }
        return src.hasPrefix("/") ? src : nil
    }

    // Existing host volumes work with either root. New volumes start with the tree at guest.
    static func volumeSource(_ src: String, guest: String, rootfs: String, startwd: String, lower: String? = nil) throws -> String {
        if let path = bindPath(src, startwd: startwd) { return path }
        guard !src.contains("/"), !src.isEmpty else { throw Failure("a volume name is one path component") }
        let v = Store.volume(src)
        if v == Store.legacyVolume(src) { return v }
        guard Layers.isStore(rootfs) else {
            throw Failure("volume \(src) needs a name store. Recreate the container to use it with the new layout.")
        }
        if Layers.isStore(v) { return v }
        Store.mkdirs("\(Store.home)/store.noindex/v")
        let tmp = "\(Store.home)/store.noindex/v/.\(src).\(UUID().uuidString)"
        try Layers.volume(lower: lower, upper: rootfs, guest, at: tmp)
        if rename(tmp, v) != 0 { Store.removeRoot(tmp) }  // another container may have made it first
        guard Layers.isStore(v) else { throw Failure("volume \(src): cannot be made") }
        return v
    }
}
