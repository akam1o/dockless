import CryptoKit
import Darwin
import DocklessKit
import Foundation

extension Build.Builder {
    // ---- COPY and ADD
    func loadIgnore(_ path: String) {
        for line in ((try? String(contentsOfFile: path, encoding: .utf8)) ?? "").split(whereSeparator: { $0 == "\n" || $0 == "\r\n" }) {
            let s = line.trimmingCharacters(in: CharacterSet(charactersIn: "\r")).trimmingCharacters(in: .whitespaces)
            if s.isEmpty || s.hasPrefix("#") { continue }
            if ignore.count < 4096, let p = Self.pattern(s) { ignore.append(p) }
        }
        ignoreHasExceptions = ignore.contains { $0.negate }
    }
    func ignored(_ rel: String) -> Bool { Self.matches(ignore, rel) }

    // what .dockerignore leaves out, taken from a clone of the context (rel: the clone's place in it)
    func prune(_ path: String, rel: String) {
        for n in (try? FileManager.default.contentsOfDirectory(atPath: path)) ?? [] {
            let r = rel.isEmpty ? n : "\(rel)/\(n)"
            let p = "\(path)/\(n)"
            let isDir = Store.isDir(p) && !((try? FileManager.default.destinationOfSymbolicLink(atPath: p)) != nil)
            if ignored(r) && !(isDir && ignoreHasExceptions) {
                Store.rmrf(p)
            } else if isDir {
                prune(p, rel: r)
            }
        }
    }

    // a --chown's ids, names from the stage's passwd and group; nil: none given
    func ownerIDs(_ spec: String?, _ st: Stage) throws -> (uid: Int, gid: Int)? {
        guard let spec, !spec.isEmpty else { return nil }
        let parts = spec.split(separator: ":", maxSplits: 1).map(String.init)
        let invalid = Failure("--chown=\(spec): uid and gid must be in 0...4294967295")
        guard !parts.isEmpty else { throw invalid }
        for part in parts where Int(part) == nil {
            // A decimal too large even for Int is not a user or group name.
            let digits = part.dropFirst(part.first == "-" || part.first == "+" ? 1 : 0)
            if !digits.isEmpty && digits.allSatisfy({ ("0"..."9").contains($0) }) { throw invalid }
        }
        var uid = Int(parts[0]) ?? 0
        var gid = parts.count > 1 ? Int(parts[1]) ?? 0 : uid
        let accounts = Run.Accounts(st.root, lower: st.lower)
        if Int(parts[0]) == nil, let ids = accounts.ids(parts[0]) {
            uid = ids.0
            if parts.count == 1 { gid = ids.1 }
        }
        if parts.count > 1, Int(parts[1]) == nil, let g = accounts.groupID(parts[1]) { gid = g }
        guard UInt32(exactly: uid) != nil, UInt32(exactly: gid) != nil else { throw invalid }
        return (uid, gid)
    }
    struct CopyOpts {
        var fromContext = false
        var chown: String?, chmod: String?
        var exclude: [Pattern] = []
        var store: Layers.Stage?  // (a stage's name store: dst a guest path, written through it)
        var owner: (uid: Int, gid: Int)?  // (--chown's, resolved once)
    }

    // src (a file or directory on the host) to dst, recording owner and mode. Without a store,
    // hashed into h. rel: the path in the context (for .dockerignore); xrel: in what is copied (for
    // --exclude). An excluded directory is still walked when an exception may bring back what it holds,
    // made only when something is (lazy).
    func copyTree(
        _ src: String, _ dst: String, rel: String, xrel: String, _ o: CopyOpts, _ h: inout SHA256, lazy: Bool = false
    ) throws {
        var sb = stat()
        guard lstat(src, &sb) == 0 else { throw Failure("\(src): \(String(cString: strerror(errno)))") }
        let isDir = (sb.st_mode & S_IFMT) == S_IFDIR
        let byIgnore = o.fromContext && !rel.isEmpty && ignored(rel)
        let byExclude = !xrel.isEmpty && Self.matches(o.exclude, xrel)
        let skip = byIgnore || byExclude
        if skip && !(isDir && (!byIgnore || ignoreHasExceptions) && (!byExclude || o.exclude.contains { $0.negate })) { return }
        func check(_ r: Int32) throws { if r != 0 { throw Failure("\(dst): \(String(cString: strerror(-r)))") } }
        if !skip {
            if let store = o.store {
                if lazy { try check(store.mkdir((dst as NSString).deletingLastPathComponent, mode: 0o755)) }
            } else {
                h.update(data: Data(rel.utf8) + [0])
                h.update(data: Data("mode=\(Self.recordedMode(src) ?? "-")".utf8) + [0])
            }
        }
        let uid = o.owner?.uid ?? 0
        let gid = o.owner?.gid ?? 0
        switch sb.st_mode & S_IFMT {
        case S_IFDIR:
            if let store = o.store, !skip { try check(store.mkdir(dst, mode: Self.guestMode(src, sb), uid: o.owner?.uid ?? -1, gid: o.owner?.gid ?? -1)) }
            let names = try FileManager.default.contentsOfDirectory(atPath: src).sorted { $0.utf8.lexicographicallyPrecedes($1.utf8) }
            for n in names {
                try copyTree(
                    "\(src)/\(n)", dst == "/" ? "/\(n)" : "\(dst)/\(n)", rel: rel.isEmpty ? n : "\(rel)/\(n)", xrel: xrel.isEmpty ? n : "\(xrel)/\(n)", o,
                    &h, lazy: lazy || skip)
            }
        case S_IFLNK:
            let link = try FileManager.default.destinationOfSymbolicLink(atPath: src)
            if let store = o.store {
                try check(store.symlink(dst, link, uid: uid, gid: gid))
            } else {
                h.update(data: Data(link.utf8))
            }
        case S_IFREG:
            let fd = open(src, O_RDONLY | O_CLOEXEC)
            guard fd >= 0 else { throw Failure("\(src): \(String(cString: strerror(errno)))") }
            defer { close(fd) }
            if let store = o.store {
                try check(store.file(dst, from: fd, mode: o.chmod.flatMap { mode_t($0, radix: 8) } ?? Self.guestMode(src, sb), uid: uid, gid: gid))
                return
            }
            var buf = [UInt8](repeating: 0, count: 65536)
            while true {
                let n = read(fd, &buf, buf.count)
                if n <= 0 { break }
                h.update(data: buf[0..<n])
            }
        default: return
        }
    }

    // the mode a stage's file has for the guest: the recorded one (set-ID bits, modes the Mac user
    // cannot work with), else the Mac's
    static func guestMode(_ p: String, _ sb: stat) -> mode_t {
        recordedMode(p).flatMap { mode_t($0, radix: 8) }.map { $0 & 0o7777 } ?? sb.st_mode & 0o7777
    }
    static func recordedMode(_ p: String) -> String? {
        var b = [CChar](repeating: 0, count: 16)
        let n = getxattr(p, "dev.tnayuki.dockless.mode", &b, b.count - 1, 0, XATTR_NOFOLLOW)
        return n > 0 ? String(decoding: b.prefix(n).map { UInt8(bitPattern: $0) }, as: UTF8.self) : nil
    }

    static func isArchive(_ p: String) -> Bool { [".tar", ".tar.gz", ".tgz", ".tar.bz2", ".tar.xz", ".tar.zst"].contains { p.hasSuffix($0) && p.count > $0.count } }

    // ADD <url>: fetched (https, or http) into the build's directory, once a build; its digest checked
    // against --checksum and keyed on
    func download(_ url: String, checksum: String?) throws -> (path: String, digest: String) {
        if let c = checksum, !(c.hasPrefix("sha256:") && Store.validDigest(c)) { throw Failure("ADD --checksum=\(c): sha256:<64 hex digits>") }
        var got = downloads[url]
        if got == nil {
            let path = scratch("d")
            var g: Registry.Get? = nil
            for attempt in 0..<3 {  // a dropped connection or a server error: once more
                if attempt > 0 { sleep(UInt32(attempt * 2)) }
                let fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0o600)
                guard fd >= 0 else { throw Failure("\(path): \(String(cString: strerror(errno)))") }
                let fh = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
                g = Registry.Get(.file(fh))
                g!.plainHTTP = true
                warn("dockless build: fetching HTTP source")
                let st = g!.run(url, authorization: nil, accept: nil)
                try? fh.close()
                if st != 0 && st < 500 && st != 429 { break }
            }
            guard let g, (200..<300).contains(g.status) else { throw Failure("ADD: download failed (HTTP \(g?.status ?? 0))") }
            if let lm = g.lastModified {  // the file's time, as Docker sets it
                let f = DateFormatter()
                f.locale = Locale(identifier: "en_US_POSIX")
                f.dateFormat = "EEE, dd MMM yyyy HH:mm:ss zzz"
                if let d = f.date(from: lm) {
                    var tv = [timeval(tv_sec: Int(d.timeIntervalSince1970), tv_usec: 0), timeval(tv_sec: Int(d.timeIntervalSince1970), tv_usec: 0)]
                    utimes(path, &tv)
                }
            }
            got = (path, "sha256:" + Store.hex(g.hasher.finalize()))
            downloads[url] = got
        }
        if let c = checksum, c != got!.digest { throw Failure("ADD: checksum mismatch (got \(got!.digest))") }
        return got!
    }

    // Copy directly between name stores, preserving Linux filenames and links.
    func copyLayer(
        _ st: Stage, store: Layers.Stage, chain slw: String, path: String, isDir: Bool, to t: String,
        owner: (uid: Int, gid: Int)?, fileMode: mode_t? = nil, filter: Layers.CopyFilter? = nil
    ) throws {
        // Let the archive create a new directory with its own mode.
        let merge = isDir && (st.chain != nil || store.mode(t) != 0)
        let into = merge ? t : (t as NSString).deletingLastPathComponent
        if merge {
            let r = store.mkdir(t, mode: 0o755)
            if r != 0 { throw Failure("\(t): \(String(cString: strerror(-r)))") }
        }
        let tar = scratch("x")
        defer { unlink(tar) }
        let fd = open(tar, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0o600)
        guard fd >= 0 else { throw Failure("\(tar): \(String(cString: strerror(errno)))") }
        let top = merge ? "." : (t as NSString).lastPathComponent
        let ok = Layers.copyTar(slw, path, top: top, to: fd, firstLayer: st.chain == nil, filter: filter)
        close(fd)
        guard ok else { throw Failure("\(path): could not be read from its stage") }
        do {
            try Layers.put(
                lower: st.lower, upper: st.root, into, tar: tar, owner: owner, fileMode: fileMode,
                keepDirModes: st.chain == nil)
        } catch { throw Failure("COPY \(path): \(error)") }
    }

    // COPY/ADD [opts] src... dest
    func copy(_ st: Stage, _ w: [String], add: Bool, dry: Bool, _ h: inout SHA256) throws {
        var from: String?
        var o = CopyOpts()
        var parents = false
        var checksum: String?
        var i = 0
        while i < w.count && w[i].hasPrefix("--") {
            let kv = w[i].dropFirst(2).split(separator: "=", maxSplits: 1).map(String.init)
            let v = kv.count > 1 ? kv[1] : ""
            switch kv[0] {
            case "from": from = v
            case "chown": o.chown = v
            case "chmod":
                guard mode_t(v, radix: 8) != nil else { throw Failure("--chmod=\(v): an octal mode") }
                o.chmod = v
            case "parents": parents = v != "false"
            case "exclude": if let p = Self.pattern(v) { o.exclude.append(p) }
            case "checksum": checksum = v
            case "link", "keep-git-dir", "unpack": break  // (--link: the same files, layered or not)
            default: throw Failure("\(add ? "ADD" : "COPY") --\(kv[0]) is not supported")
            }
            i += 1
        }
        guard w.count - i >= 2 else { throw Failure("COPY needs a source and a destination") }
        let dest = w[w.count - 1]
        let archive = !parents && o.exclude.isEmpty && !add
        let source = try sourceRoot(from, export: !archive)
        let srcroot = source.root
        let copyChain = archive ? source.lower : nil
        o.fromContext = from == nil
        // destination: relative to WORKDIR; a trailing slash (or several sources) means a directory
        let destabs = dest.hasPrefix("/") ? dest : "\(st.workdir)/\(dest)"
        var destDir = destabs.hasSuffix("/") || w.count - i > 2 || parents
        var destPath = ""
        let store = dry ? nil : try Self.stageStore(st)  // (a name store: destPath and targets are guest paths)
        o.store = store
        o.owner = store == nil ? nil : try ownerIDs(o.chown, st)
        if store != nil {
            var parent = destabs
            if !destDir, let sl = parent.lastIndex(of: "/") { parent = String(parent[..<sl]) }
            // (the image's directories on the way copied up first; one there at the destination: into it)
            guard try Self.layerDir(st, parent.isEmpty ? "/" : parent) != nil else { throw Failure("destination \(destabs) is not a plain directory") }
            _ = Layers.up(lower: st.lower, upper: st.root, destabs)
            destPath = Self.cleanPath(parent)
        }
        func join(_ a: String, _ b: String) -> String { a == "/" ? "/\(b)" : "\(a)/\(b)" }
        // where a source named base goes: into the destination directory, or the destination itself (into
        // it when it is a directory already); the whole destination stays in the root, its last component no link
        func target(_ store: Layers.Stage, _ base: String, isDir: Bool) throws -> String {
            if destDir { return isDir ? destPath : join(destPath, base) }
            let t = Self.cleanPath(destabs)
            if t == "/" && !isDir { throw Failure("destination \(destabs) leaves the root") }
            let m = store.mode(t) & UInt32(S_IFMT)
            if m == UInt32(S_IFDIR) && !isDir { return join(t, base) }
            if m != 0 && m != UInt32(S_IFDIR) && isDir { throw Failure("destination \(destabs) is not a directory") }
            return t
        }
        for k in i..<(w.count - 1) {
            if Self.isGitSource(w[k]) { throw Failure("\(w[k]): ADD from a git repository is not supported") }
            if Self.isURL(w[k]) {
                guard add else { throw Failure("COPY cannot take a URL (\(w[k])); ADD can") }
                let (path, digest) = try download(w[k], checksum: checksum)
                let name = Self.urlFileName(w[k])
                h.update(data: Data("\(name)\0\(digest)".utf8))
                guard let store else { continue }
                let t = try target(store, name, isDir: false)
                var h2 = SHA256()
                try copyTree(path, t, rel: name, xrel: "", CopyOpts(chmod: o.chmod, store: store, owner: o.owner), &h2)
                continue
            }
            if checksum != nil { throw Failure("ADD --checksum is for URLs") }
            var rel = Substring(w[k])
            while rel.hasPrefix("./") { rel = rel.dropFirst(2) }
            rel = rel.drop(while: { $0 == "/" })  // from the source's root (the context's, or the stage's)
            if rel.split(separator: "/").contains("..") { throw Failure("\(w[k]) leaves the context") }
            // --parents keeps the source's directories (those after a /./ only)
            let pivot = rel.range(of: "/./").map { rel.distance(from: rel.startIndex, to: $0.upperBound) }
            var matches: [String] = []
            if rel.contains(where: { "*?[".contains($0) }) {  // * and ? against the directory's entries
                let sl = rel.lastIndex(of: "/")
                let dir = sl.map { String(rel[..<$0]) } ?? ""
                let pat = sl.map { String(rel[rel.index(after: $0)...]) } ?? String(rel)
                let entries: [String]
                if let chain = source.lower {
                    entries = try Layers.copyNames(chain, Self.cleanPath(dir), matching: pat, firstLayer: st.chain == nil)
                } else {
                    let names = (try? FileManager.default.contentsOfDirectory(atPath: "\(srcroot)/\(dir)")) ?? []
                    entries = names.filter { !$0.hasPrefix(".") && fnmatch(pat, $0, 0) == 0 }
                }
                matches = entries.sorted().map { dir.isEmpty ? $0 : "\(dir)/\($0)" }
                if matches.isEmpty && !dir.contains(where: { "*?[".contains($0) }) { throw Failure("\(w[k]): no source files were specified") }
                destDir = true
            } else {
                matches.append(String(rel))
            }
            for m in matches {
                let base = m.split(separator: "/").last.map(String.init) ?? m
                // from a chain into a store: the chain's entries as they are (names the Mac would fold kept apart)
                if let slw = copyChain {
                    let path = Self.cleanPath(m)
                    let (isDir, digest) = try Layers.copySource(slw, path, firstLayer: st.chain == nil, dry: dry)
                    guard let store else {
                        h.update(data: digest)
                        continue
                    }
                    let t = try target(store, base, isDir: isDir)
                    try copyLayer(
                        st, store: store, chain: slw, path: path, isDir: isDir, to: t, owner: o.owner,
                        fileMode: o.chmod.flatMap { mode_t($0, radix: 8) })
                    continue
                }
                if let chain = source.lower {
                    let excluded = Self.matches(o.exclude, base)
                    let src = try Layers.copySource(chain, Self.cleanPath(m), firstLayer: st.chain == nil && !excluded, dry: false)
                    if excluded && !src.directory { continue }
                }
                // no link on the way: a stage's /x -> /Users/... must not copy the Mac's files
                guard let src = Store.beneath(srcroot, m.isEmpty ? "." : m) else { throw Failure("\(m): leaves its root") }
                var sb = stat()
                guard lstat(src, &sb) == 0 else { throw Failure("\(m): not found") }
                let isDir = (sb.st_mode & S_IFMT) == S_IFDIR
                let crel = String(Self.cleanPath(m).dropFirst())
                guard let store else {
                    try copyTree(src, "", rel: crel, xrel: isDir ? "" : base, o, &h)
                    continue
                }
                if add && (sb.st_mode & S_IFMT) == S_IFREG && Self.isArchive(src) {  // ADD unpacks a local archive into the destination
                    do { try Layers.put(lower: st.lower, upper: st.root, destPath, tar: src, owner: st.chain == nil ? (0, 0) : nil) } catch {
                        throw Failure("ADD \(m): unpacking failed: \(error)")
                    }
                    continue
                }
                var t: String
                if parents {
                    let kept = String(Self.cleanPath(pivot.map { String(m.dropFirst($0)) } ?? m).dropFirst())
                    let p = kept.isEmpty ? destPath : join(destPath, kept)
                    if p == destPath && !isDir { throw Failure("\(m): leaves the destination") }
                    let up = (p as NSString).deletingLastPathComponent
                    let r = store.mkdir(up, mode: 0o755)
                    if r != 0 { throw Failure("\(up): \(String(cString: strerror(-r)))") }
                    t = p
                } else {
                    // a directory's contents go into the destination itself (COPY dir /x makes /x, with the
                    // source's mode)
                    t = try target(store, base, isDir: isDir)
                }
                try copyTree(src, t, rel: isDir && (m.isEmpty || m == ".") ? "" : crel, xrel: isDir ? "" : base, o, &h)
            }
        }
    }
}
