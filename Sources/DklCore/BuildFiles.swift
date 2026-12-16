import CryptoKit
import Darwin
import DocklessKit
import Foundation

extension Build.Builder {
    // FileSync supplies a host tree for a local or git SourceOp. Filter it
    // before committing the snapshot used for both the digest and the COPY.
    static func importContext(_ root: String, into store: Layers.Stage, excluding patterns: [Pattern]) throws {
        let exceptions = patterns.contains { $0.negate }
        func visit(_ src: String, _ rel: String, lazy: Bool) throws {
            var sb = stat()
            guard lstat(src, &sb) == 0 else { throw Failure("\(src): \(String(cString: strerror(errno)))") }
            let dst = "/" + rel
            let skip = !rel.isEmpty && matches(patterns, rel)
            if skip && (!exceptions || sb.st_mode & S_IFMT != S_IFDIR) { return }
            func check(_ result: Int32) throws {
                if result != 0 { throw Failure("\(dst): \(String(cString: strerror(-result)))") }
            }
            if lazy && !skip { try check(store.mkdir((dst as NSString).deletingLastPathComponent, mode: 0o755)) }
            switch sb.st_mode & S_IFMT {
            case S_IFDIR:
                if !skip { try check(store.mkdir(dst, mode: guestMode(src, sb))) }
                let names = try FileManager.default.contentsOfDirectory(atPath: src).sorted { $0.utf8.lexicographicallyPrecedes($1.utf8) }
                for name in names {
                    try visit("\(src)/\(name)", rel.isEmpty ? name : "\(rel)/\(name)", lazy: lazy || skip)
                }
            case S_IFLNK:
                let link = try FileManager.default.destinationOfSymbolicLink(atPath: src)
                try check(store.symlink(dst, link, uid: 0, gid: 0))
            case S_IFREG:
                let fd = open(src, O_RDONLY | O_CLOEXEC)
                guard fd >= 0 else { throw Failure("\(src): \(String(cString: strerror(errno)))") }
                defer { close(fd) }
                try check(store.file(dst, from: fd, mode: guestMode(src, sb), uid: 0, gid: 0))
            default: break
            }
        }
        try visit(root, "", lazy: false)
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

    static func httpFileName(_ url: URL, override: String?) throws -> String {
        let name = override ?? (url.path.isEmpty || url.path == "/" ? "download" : url.lastPathComponent)
        guard !name.isEmpty, name != ".", name != "..", !name.contains("/"), !name.utf8.contains(0) else {
            throw Failure("LLB: invalid HTTP file attributes")
        }
        return name
    }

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
                warn("dockless: fetching HTTP source")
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
        owner: (uid: Int, gid: Int)?, filter: Layers.CopyFilter? = nil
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
                lower: st.lower, upper: st.root, into, tar: tar, owner: owner,
                keepDirModes: st.chain == nil)
        } catch { throw Failure("COPY \(path): \(error)") }
    }
}
