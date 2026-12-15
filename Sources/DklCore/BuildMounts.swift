import CryptoKit
import Darwin
import DocklessKit
import Foundation

extension Build.Builder {
    // what a mount adds to the step's key: its spec, and for a bind the contents it shows (the context's
    // files, or the stage's key); a cache's contents and a secret's value never
    func mountKey(_ m: Mount) throws -> String {
        var k = "\(m.type)|\(m.target)|\(m.source)|\(m.from ?? "")|\(m.id)|\(m.sharing)|\(m.readonly)|\(m.mode.map { String($0, radix: 8) } ?? "")"
        k += "|\(m.uid.map(String.init) ?? "")|\(m.gid.map(String.init) ?? "")|\(m.required)|\(m.env ?? "")|\(m.targetGiven)"
        if m.type == "bind" {
            let (root, key, _) = try sourceRoot(m.from)
            if m.from == nil {
                var h = SHA256()
                let rel = String(Self.cleanPath(m.source).dropFirst())
                try copyTree(try Self.inside(root, m.source), "", rel: rel, xrel: "", CopyOpts(fromContext: true), &h)
                k += "|" + Store.hex(h.finalize())
            } else {
                k += "|" + key
            }
        }
        return k
    }

    // One lock per ID across both layouts. Shared users release it as soon as the cache is ready.
    func cacheMount(_ m: Mount, undo: inout [() -> Void]) throws -> String {
        let paths = Store.cachePaths(m.id)
        let failure = Failure("--mount id=\(m.id): cannot lock the cache")
        Store.mkdirs("\(Store.home)/b/mounts")
        let fd = open(paths.old + ".lock", O_CREAT | O_RDWR | O_CLOEXEC, 0o600)
        guard fd >= 0 else { throw failure }
        var keep = false
        defer { if !keep { close(fd) } }
        while flock(fd, m.sharing == "private" ? LOCK_EX | LOCK_NB : LOCK_EX) != 0 {
            if errno == EINTR { continue }
            guard m.sharing == "private", errno == EWOULDBLOCK else { throw failure }
            let tmp = scratch("c")
            try makeCache(m, at: tmp)
            undo.append { Store.removeRoot(tmp) }
            return tmp
        }
        if m.sharing != "shared" {
            keep = true
            undo.append { close(fd) }
        }
        for path in [paths.old, paths.store] {
            var sb = stat()
            if lstat(path, &sb) != 0 {
                if errno == ENOENT { continue }
                throw Failure("--mount id=\(m.id): cannot inspect \(path)")
            }
            guard sb.st_mode & S_IFMT == S_IFDIR else { throw Failure("--mount id=\(m.id): \(path) is not a directory") }
            if path == paths.store {
                guard Layers.isStore(path) else { throw Failure("--mount id=\(m.id): cannot read cache store at \(path)") }
            }
            return path
        }
        Store.mkdirs("\(Store.home)/store.noindex/m")
        try makeCache(m, at: paths.store)
        return paths.store
    }

    // Publish the cache after its contents, mode and owner are in place.
    func makeCache(_ m: Mount, at path: String) throws {
        let tmp = path + "." + UUID().uuidString
        let failure = Failure("--mount id=\(m.id): cannot initialize the cache at \(path)")
        let mode = m.mode ?? 0o755
        let uid = m.uid ?? 0
        let gid = m.gid ?? 0
        var published = false
        defer { if !published { Store.removeRoot(tmp) } }
        var copied = false
        if let from = m.from {
            let src = try sourceRoot(from)
            try Layers.volume(lower: src.lower, upper: nil, m.source, at: tmp)
            copied = try src.lower != nil && Store.isDir(Self.inside(src.root, m.source))
        } else if !Layers.createStore(tmp, dev: false) {
            throw failure
        }
        if !copied && !Layers.setRoot(tmp, mode: mode, uid: uid, gid: gid) { throw failure }
        guard renamex_np(tmp, path, UInt32(RENAME_EXCL)) == 0 else { throw failure }
        published = true
    }

    // One request per lock, in the same order for every RUN.
    static func cacheOrder(_ mounts: [Mount]) -> [(String, Mount)] {
        var requests: [String: Mount] = [:]
        for m in mounts where m.type == "cache" {
            let key = Store.cachePaths(m.id).old
            if var first = requests[key] {
                if first.sharing == "shared" || m.sharing == "locked" { first.sharing = m.sharing }
                requests[key] = first
            } else {
                requests[key] = m
            }
        }
        return requests.sorted { $0.key < $1.key }
    }

    // the -v options and environment a RUN's mounts become, and what to undo after it
    func prepareMounts(_ st: Stage, _ mounts: [Mount]) throws -> (volumes: [String], env: [String], undo: [() -> Void]) {
        _ = try Self.stageStore(st)
        var heldCaches: [String: String] = [:]
        var vols: [String] = []
        var env: [String] = []
        var undo: [() -> Void] = []
        var ok = false
        defer { if !ok { undo.reversed().forEach { $0() } } }
        for m in mounts {
            guard !m.target.contains(":") else { throw Failure("--mount target=\(m.target): no colons") }
            if let o = mounts.first(where: { $0.target != m.target && m.target.hasPrefix($0.target + "/") }) {
                throw Failure("--mount target=\(m.target) is inside another mount (\(o.target)): not supported")
            }
        }
        for (key, m) in Self.cacheOrder(mounts) {
            heldCaches[key] = try cacheMount(m, undo: &undo)
        }
        for m in mounts {
            switch m.type {
            case "bind":
                let (root, _, _) = try sourceRoot(m.from)
                let src = try Self.inside(root, m.source)
                guard Store.exists(src) else { throw Failure("--mount source=\(m.source): not found") }
                if !m.readonly || (m.from == nil && !ignore.isEmpty) {
                    // writable (writes are discarded) or the context without what .dockerignore leaves out: a clone
                    let c = scratch("m")
                    if clonefile(src, c, UInt32(CLONE_NOOWNERCOPY)) != 0 && Store.run("/bin/cp", ["-R", "-p", src, c], quiet: true) != 0 {
                        throw Failure("--mount source=\(m.source): cannot copy")
                    }
                    undo.append { Store.rmrf(c) }
                    if m.from == nil { prune(c, rel: String(Self.cleanPath(m.source).dropFirst())) }
                    vols.append("\(c):\(m.target)\(m.readonly ? ":ro" : "")")
                } else {
                    vols.append("\(src):\(m.target):ro")
                }
            case "cache":
                let host = heldCaches[Store.cachePaths(m.id).old]!
                vols.append("\(host):\(m.target)\(m.readonly ? ":ro" : "")")
            case "tmpfs":
                let t = scratch("t")
                guard mkdir(t, 0o700) == 0 else { throw Failure("cannot create temporary mount") }
                undo.append { Store.rmrf(t) }
                guard chmod(t, 0o1777) == 0 else { throw Failure("cannot set temporary mount mode") }
                vols.append("\(t):\(m.target):tmpfs=\(m.tmpfsSize)")
            case "ssh":
                guard let buildSession else { throw Failure("SSH mount requires a build session") }
                if let socket = try SSHMount.open(m, session: buildSession) {
                    undo.append { socket.stop() }
                    vols.append("\(socket.path):\(m.target):ro")
                }
            case "secret":
                // a private copy (mode 0600 on the Mac, the mount's mode for the guest) mounted read-only and
                // removed after the step, or a variable for the step only: never in the root or the cache
                guard var value = try secretProvider?(m.id) else {
                    if m.required { throw Failure("secret \(m.id) is required") }
                    continue
                }
                if let e = m.env { env.append("\(e)=\(String(decoding: value, as: UTF8.self))") }
                if m.env != nil && !m.targetGiven { continue }
                mkdir("\(dir)/s", 0o700)
                serial += 1
                let f = "\(dir)/s/\(serial)"
                let fd = open(f, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
                guard fd >= 0 else { throw Failure("secret \(m.id): \(String(cString: strerror(errno)))") }
                undo.append { unlink(f) }
                let n = value.withUnsafeBytes { write(fd, $0.baseAddress, $0.count) }
                close(fd)
                value.resetBytes(in: 0..<value.count)
                guard n == value.count else { throw Failure("secret \(m.id): write failed") }
                let mode = String(m.mode ?? 0o400, radix: 8)
                setxattr(f, "dev.tnayuki.dockless.mode", mode, mode.utf8.count, 0, XATTR_NOFOLLOW)
                if (m.uid ?? 0) != 0 || (m.gid ?? 0) != 0 {
                    let v = "\(m.uid ?? 0):\(m.gid ?? 0)"
                    setxattr(f, "dev.tnayuki.dockless.owner", v, v.utf8.count, 0, XATTR_NOFOLLOW)
                }
                vols.append("\(f):\(m.target):ro")
            default: throw Failure("--mount type=\(m.type) is not supported")
            }
        }
        guard vols.count <= 32 else { throw Failure("RUN: more than 32 mounts") }
        ok = true
        return (vols, env, undo)
    }

    // the places dockless makes in the root for mounts that land where nothing is (deepest first), so that
    // those still empty after the step can go: the layer keeps no mount points, as BuildKit's
    static func stubs(_ st: Stage, _ guest: String) throws -> [String] {
        let s = try stageStore(st)
        var out: [String] = []
        var g = ""
        var missing = false
        for c in guest.split(separator: "/") {
            g += "/" + c
            if missing || s.mode(g) == 0 {
                missing = true
                out.append(g)
            }
        }
        return out.reversed()
    }
    static func removeStubs(_ st: Stage, _ paths: [String]) throws -> Bool {
        let s = try stageStore(st)
        var removed = false
        for p in paths.sorted(by: { $0.count > $1.count }) where s.removeEmpty(p) { removed = true }
        return removed
    }
}
