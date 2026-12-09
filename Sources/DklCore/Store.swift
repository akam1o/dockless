// What dockless keeps on disk, under ~/.dockless (or $DOCKLESS_HOME), kept short because unix socket paths
// inside a container become host paths, and macOS caps those at 104 bytes:
//   blobs/sha256/<hex>   layers and configs as fetched (a layer goes once unpacked)
//   refs/<ref>           the image id (config digest) a reference resolved to
//   i/<id>/rootfs        an image's unpacked root filesystem, with config.json beside it
//   c/<id>/rootfs        a container's root filesystem, an APFS clone of its image's
//   b/                   builds under way, and the build cache
//   volumes/<name>       named volumes
import CryptoKit
import Darwin
import Foundation

struct Failure: Error, CustomStringConvertible {
    let message: String
    init(_ message: String) { self.message = message }
    var description: String { message }
}

public func warn(_ s: String) { FileHandle.standardError.write(Data((s + "\n").utf8)) }

public enum Store {
    // ~/.dockless, made private on first use; refused unless it is a directory of ours others cannot write.
    // Unit tests point it at a directory of their own.
    nonisolated(unsafe) static var homeOverride: String?
    static var home: String { homeOverride ?? defaultHome }
    static let defaultHome: String = {
        let h = ProcessInfo.processInfo.environment["DOCKLESS_HOME"] ?? "\(NSHomeDirectory())/.dockless"
        mkdir(h, 0o700)
        guard let real = realpath(h, nil) else {
            warn("dockless: \(h): \(String(cString: strerror(errno)))")
            exit(125)
        }
        defer { free(real) }
        let abs = String(cString: real)  // mkdirs and the containers' paths want it absolute
        var st = stat()
        if lstat(h, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR || st.st_uid != getuid() || (st.st_mode & 0o022) != 0 {
            warn("dockless: \(h) must be a directory owned by you and not writable by others")
            exit(125)
        }
        return abs
    }()

    static func mkdirs(_ path: String) {
        var p = ""
        for c in path.split(separator: "/", omittingEmptySubsequences: false).dropFirst() {
            p += "/" + c
            mkdir(p, 0o700)
        }
    }

    // a program's exit status (-1 if it could not start); stderr to /dev/null when quiet
    @discardableResult
    static func run(_ path: String, _ args: [String], quiet: Bool = false) -> Int32 {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: path)
        p.arguments = args
        if quiet { p.standardError = FileHandle.nullDevice }
        do { try p.run() } catch { return -1 }
        p.waitUntilExit()
        return p.terminationReason == .exit ? p.terminationStatus : -1
    }

    // a program's standard output, as lines, and its exit status
    static func lines(_ path: String, _ args: [String]) -> (lines: [String], status: Int32) {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: path)
        p.arguments = args
        let out = Pipe()
        p.standardOutput = out
        p.standardError = FileHandle.nullDevice
        do { try p.run() } catch { return ([], -1) }
        let data = out.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        let text = String(decoding: data, as: UTF8.self)
        return (text.split(separator: "\n", omittingEmptySubsequences: true).map(String.init), p.terminationReason == .exit ? p.terminationStatus : -1)
    }

    // a tree that may hold directories nobody can write (an image's 0555 ones, before a pull made them
    // usable): what rm leaves is made writable and removed again
    static func rmrf(_ path: String) {
        run("/bin/rm", ["-rf", path], quiet: true)
        var st = stat()
        if lstat(path, &st) == 0 {
            // directories only, parents before what they hold (a file may live on elsewhere through a hard link)
            run("/usr/bin/find", [path, "-type", "d", "-exec", "/bin/chmod", "u+rwx", "{}", ";"], quiet: true)
            run("/bin/rm", ["-rf", path], quiet: true)
        }
    }

    static func exists(_ path: String) -> Bool {
        var st = stat()
        return stat(path, &st) == 0
    }
    public static func isDir(_ path: String) -> Bool {
        var st = stat()
        return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
    }

    static func hex(_ d: some Sequence<UInt8>) -> String { d.map { String(format: "%02x", $0) }.joined() }
    static func sha256(_ data: Data) -> String { hex(SHA256.hash(data: data)) }

    // "sha256:" and 64 lowercase hex digits, nothing else: digests become file names
    static func validDigest(_ d: String?) -> Bool {
        guard let d, d.hasPrefix("sha256:"), d.utf8.count == 71 else { return false }
        return d.utf8.dropFirst(7).allSatisfy { ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }
    }
    static func isID(_ s: String) -> Bool { s.utf8.count == 64 && s.utf8.allSatisfy { ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) } }

    // rootfs/rel when rel stays beneath rootfs: no absolute path, no "..", and no symlink or file among
    // the directories on the way (a lower layer's symlink must not carry a deletion outside)
    static func beneath(_ rootfs: String, _ rel: String) -> String? {
        var r = Substring(rel)
        while r.hasPrefix("./") { r = r.dropFirst(2) }
        if r.hasPrefix("/") { return nil }
        let parts = r.split(separator: "/")
        var cur = rootfs
        for (k, c) in parts.enumerated() {
            if c == ".." { return nil }
            if c == "." { continue }
            cur += "/" + c
            var st = stat()
            if k + 1 < parts.count && lstat(cur, &st) == 0 && (st.st_mode & S_IFMT) != S_IFDIR { return nil }
        }
        return cur
    }

    // ---- references
    struct Ref {
        var registry, repo, tag: String
        init(_ s: String) {
            var rest = Substring(s)
            if let slash = rest.firstIndex(of: "/") {
                let first = rest[..<slash]
                if first.contains(".") || first.contains(":") || s.hasPrefix("localhost/") {
                    // docker.io is Docker Hub's name, registry-1.docker.io its address (Docker's clients send the former)
                    registry = first == "docker.io" || first == "index.docker.io" ? "registry-1.docker.io" : String(first)
                    rest = rest[rest.index(after: slash)...]
                } else {
                    registry = "registry-1.docker.io"
                }
            } else {
                registry = "registry-1.docker.io"
            }
            if let at = rest.firstIndex(of: "@") {
                tag = String(rest[rest.index(after: at)...])
                rest = rest[..<at]
            } else if let colon = rest.lastIndex(of: ":"), !rest[colon...].contains("/") {
                tag = String(rest[rest.index(after: colon)...])
                rest = rest[..<colon]
            } else {
                tag = "latest"
            }
            repo = registry == "registry-1.docker.io" && !rest.contains("/") ? "library/\(rest)" : String(rest)
        }
        // a registry on this Mac's loopback (localhost:5000, 127.0.0.1:5000) may be spoken to over plain
        // HTTP when it does not answer HTTPS, as Docker treats it (Registry.Client)
        var loopback: Bool { Ref.isLoopback(registry.hasPrefix("[") ? String(registry.prefix { $0 != "]" }.dropFirst()) : String(registry.split(separator: ":").first ?? "")) }
        static func isLoopback(_ host: String) -> Bool { host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]" }
        var base: String { "https://\(registry)" }
        // a file name for the reference
        var key: String { String("\(registry)/\(repo):\(tag)".map { $0 == "/" || $0 == ":" || $0 == "@" ? "_" : $0 }) }
    }

    // ---- images
    // a ref file: the image id, then the reference as it was given (for names the API reports; files
    // from before that hold the id alone)
    static func refID(_ path: String) -> String {
        String(((try? String(contentsOfFile: path, encoding: .utf8)) ?? "").split(separator: "\n").first ?? "").trimmingCharacters(in: .whitespaces)
    }
    static func refName(_ path: String) -> String? {
        let l = ((try? String(contentsOfFile: path, encoding: .utf8)) ?? "").split(separator: "\n")
        return l.count > 1 ? String(l[1]) : nil
    }

    // an image's directory, by reference or by id (a prefix of at least 6 hex digits naming one)
    static func imageDir(_ ref: String) -> String? {
        var id = refID("\(home)/refs/\(Ref(ref).key)")
        if !isID(id) {
            let p = ref.utf8
            guard p.count >= 6, p.count <= 64, p.allSatisfy({ ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }) else { return nil }
            let all = ((try? FileManager.default.contentsOfDirectory(atPath: "\(home)/i")) ?? []).filter { isID($0) && $0.hasPrefix(ref) }
            guard all.count == 1 else { return nil }
            id = all[0]
        }
        let dir = "\(home)/i/\(id)"
        return exists(dir) ? dir : nil
    }

    struct ImageConfig {
        var env: [String] = [], entrypoint: [String] = [], cmd: [String] = []
        var workdir = "", user = ""
        var healthcheck: [String: Any]?  // Test, Interval, Timeout, StartPeriod, StartInterval (ns), Retries: compose reads it
    }
    static func imageConfig(_ dir: String) -> ImageConfig? {
        guard let data = FileManager.default.contents(atPath: "\(dir)/config.json"),
            let j = try? JSONSerialization.jsonObject(with: data) as? [String: Any], let c = j["config"] as? [String: Any]
        else { return nil }
        var out = ImageConfig()
        out.env = (c["Env"] as? [Any])?.compactMap { $0 as? String } ?? []
        out.entrypoint = (c["Entrypoint"] as? [Any])?.compactMap { $0 as? String } ?? []
        out.cmd = (c["Cmd"] as? [Any])?.compactMap { $0 as? String } ?? []
        out.workdir = c["WorkingDir"] as? String ?? ""
        out.user = c["User"] as? String ?? ""
        out.healthcheck = c["Healthcheck"] as? [String: Any]
        return out
    }

    static func setRef(_ ref: String, _ id: String) {
        mkdirs("\(home)/refs")
        try? "\(id)\n\(ref)\n".write(toFile: "\(home)/refs/\(Ref(ref).key)", atomically: true, encoding: .utf8)
    }

    // an image goes with every reference that resolves to it
    public static func removeImage(_ ref: String) -> Bool {
        guard let dir = imageDir(ref) else { return false }
        let id = (dir as NSString).lastPathComponent
        for r in (try? FileManager.default.contentsOfDirectory(atPath: "\(home)/refs")) ?? [] where !r.hasPrefix(".") {
            if refID("\(home)/refs/\(r)") == id { unlink("\(home)/refs/\(r)") }
        }
        rmrf(dir)
        return true
    }

    // a built image: rootfs (cloned) and an OCI config, stored like a pulled one and named by tag.
    // One there already (a build all from the cache) is the same image and stays as it is; a new one
    // is made aside and renamed into place whole, never over one there
    static func registerImage(rootfs: String, config: Data, tag: String?) throws -> String {
        let id = sha256(config)
        let dir = "\(home)/i/\(id)"
        func complete() -> Bool { exists("\(dir)/config.json") }  // (written last)
        if !complete() {
            let tmp = "\(dir).tmp.\(getpid())"
            defer { rmrf(tmp) }
            rmrf(tmp)
            mkdirs(tmp)
            if clonefile(rootfs, "\(tmp)/rootfs", UInt32(CLONE_NOOWNERCOPY)) != 0 { throw Failure("clonefile: \(String(cString: strerror(errno)))") }
            try config.write(to: URL(fileURLWithPath: "\(tmp)/config.json"))
            // (another build may have put the same one there meanwhile)
            if renamex_np(tmp, dir, UInt32(RENAME_EXCL)) != 0 && !complete() { throw Failure("\(dir): \(String(cString: strerror(errno)))") }
        }
        if let tag, !tag.isEmpty { setRef(tag, id) }
        return id
    }

    // ---- containers
    static func containerDir(_ id: String) -> String { "\(home)/c/\(id)" }

    // a container's root, cloned from its image's; a random id unless one is given
    static func createContainer(image dir: String, id given: String?) throws -> (id: String, rootfs: String) {
        var id = given ?? ""
        if id.isEmpty {
            var b = [UInt8](repeating: 0, count: 6)
            arc4random_buf(&b, b.count)
            id = hex(b)
        }
        let cdir = containerDir(id)
        mkdirs(cdir)
        try "\(dir)\n".write(toFile: "\(cdir)/image", atomically: true, encoding: .utf8)  // first: a clone cut short is still a container to remove
        // cloned under another name and renamed when whole: a rootfs that exists is a complete one
        let rootfs = "\(cdir)/rootfs"
        let tmp = "\(cdir)/rootfs.tmp"
        rmrf(tmp)
        if clonefile("\(dir)/rootfs", tmp, UInt32(CLONE_NOOWNERCOPY)) != 0 { throw Failure("clonefile: \(String(cString: strerror(errno)))") }
        // /dev/shm and /dev/pts as Docker provides them (POSIX shared memory lives in /dev/shm)
        mkdirs("\(tmp)/dev/shm")
        chmod("\(tmp)/dev/shm", 0o1777)
        mkdirs("\(tmp)/dev/pts")
        if rename(tmp, rootfs) != 0 { throw Failure("\(rootfs): \(String(cString: strerror(errno)))") }
        return (id, rootfs)
    }

    public static func removeContainer(_ id: String) {
        dropPathCache(root: "\(containerDir(id))/rootfs")
        rmrf(containerDir(id))
    }

    // the engines' shared path-cache generation for a root (CDockless's sys/path.c names it so), gone with the root
    static func dropPathCache(root: String) {
        var h: UInt64 = 1_469_598_103_934_665_603
        for b in root.utf8 { h = (h ^ UInt64(b)) &* 1_099_511_628_211 }
        shm_unlink(String(format: "/dkl.%016llx", h))
    }
}
