// Pulling an image from a registry (OCI Distribution) and unpacking its layers (OCI Image Spec).
//
// Everything fetched is checked before it is used: manifests against the digest that named them,
// blobs against theirs, digests must be canonical SHA-256 ones (they become file names), only HTTPS
// is spoken (redirects included; a registry on this Mac's loopback that does not answer HTTPS is
// spoken to over HTTP, as Docker allows localhost ones, and only while it stays on loopback), and
// responses are capped. A layer's whiteouts must stay inside
// the root, device nodes are left out, and any extraction error fails the pull.
import CryptoKit
import Darwin
import Foundation

public enum Registry {
    static let maxDoc = 16 << 20  // manifests, configs, tokens
    static let maxBlob: UInt64 = 8 << 30  // one layer

    // ---- HTTP: one GET at a time, synchronously, into memory or a file
    final class Get: NSObject, URLSessionDataDelegate, @unchecked Sendable {
        enum Sink {
            case memory
            case file(FileHandle)
        }
        private let sink: Sink
        private let limit: UInt64  // the size the manifest declared for what is fetched, or the general cap
        private let done = DispatchSemaphore(value: 0)
        private(set) var body = Data()
        private(set) var hasher = SHA256()
        private(set) var written: UInt64 = 0
        private(set) var status = 0
        private(set) var challenge = ""
        private(set) var lastModified: String?
        var plainHTTP = false  // http:// too (ADD's URLs), never from https to http
        var loopbackOnly = false  // a registry on loopback: plain HTTP only while it stays there
        private var redirects = 0
        private var failed = false

        init(_ sink: Sink, limit: UInt64? = nil) {
            self.sink = sink
            switch sink {
            case .memory: self.limit = min(limit ?? UInt64(Registry.maxDoc), UInt64(Registry.maxDoc))
            case .file: self.limit = min(limit ?? Registry.maxBlob, Registry.maxBlob)
            }
        }

        static let session: URLSession = {
            let c = URLSessionConfiguration.ephemeral
            c.timeoutIntervalForRequest = 60  // no data for a minute: give up (curl's low-speed limit before)
            c.timeoutIntervalForResource = 6 * 3600
            c.httpAdditionalHeaders = ["User-Agent": "dockless/0.1"]
            c.urlCache = nil
            c.httpCookieStorage = nil
            return URLSession(configuration: c, delegate: Router(), delegateQueue: nil)
        }()

        // the session's delegate hands each task's events to its Get
        final class Router: NSObject, URLSessionDataDelegate, @unchecked Sendable {
            private let lock = NSLock()
            private var gets: [Int: Get] = [:]
            func add(_ t: URLSessionTask, _ g: Get) { lock.withLock { gets[t.taskIdentifier] = g } }
            func get(_ t: URLSessionTask) -> Get? { lock.withLock { gets[t.taskIdentifier] } }
            func remove(_ t: URLSessionTask) { _ = lock.withLock { gets.removeValue(forKey: t.taskIdentifier) } }
            func urlSession(_ s: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse, completionHandler: @escaping (URLSession.ResponseDisposition) -> Void)
            {
                get(dataTask)?.response(response)
                completionHandler(.allow)
            }
            func urlSession(_ s: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) { get(dataTask)?.data(data, dataTask) }
            func urlSession(
                _ s: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse, newRequest request: URLRequest,
                completionHandler: @escaping (URLRequest?) -> Void
            ) {
                completionHandler(get(task)?.redirect(from: task.currentRequest, to: request))
            }
            func urlSession(_ s: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
                let g = get(task)
                remove(task)
                g?.finish(error)
            }
        }

        func response(_ r: URLResponse) {
            guard let h = r as? HTTPURLResponse else { return }
            status = h.statusCode
            challenge = h.value(forHTTPHeaderField: "WWW-Authenticate") ?? ""
            lastModified = h.value(forHTTPHeaderField: "Last-Modified")
        }
        func data(_ d: Data, _ task: URLSessionTask) {
            if failed { return }
            if !(200..<300).contains(status) {  // an error's body (a 401's, say) is never the content: kept small, apart
                if body.count + d.count <= 65536 { body.append(d) }
                return
            }
            switch sink {
            case .memory:
                if UInt64(body.count + d.count) > limit {
                    failed = true
                    task.cancel()
                    return
                }
                body.append(d)
            case .file(let fh):
                written += UInt64(d.count)
                if written > limit {
                    failed = true
                    task.cancel()
                    return
                }
                hasher.update(data: d)
                do { try fh.write(contentsOf: d) } catch {
                    failed = true
                    task.cancel()
                }
            }
        }
        // HTTPS only, five hops at most, and the registry's token stays with the registry (a blob is
        // usually served from a storage host that would refuse, or keep, a second credential)
        func redirect(from old: URLRequest?, to new: URLRequest) -> URLRequest? {
            redirects += 1
            guard redirects <= 5, new.url?.scheme == "https" || (plainHTTP && new.url?.scheme == "http" && old?.url?.scheme == "http") else { return nil }
            if loopbackOnly && new.url?.scheme == "http" && !Store.Ref.isLoopback(new.url?.host ?? "") { return nil }
            var r = new
            if new.url?.host != old?.url?.host { r.setValue(nil, forHTTPHeaderField: "Authorization") }
            return r
        }
        func finish(_ error: Error?) {
            if error != nil || failed { status = 0 }
            done.signal()
        }

        // the status, 0 when the transfer failed
        func run(_ url: String, token: String?, accept: String?) -> Int {
            guard let u = URL(string: url), u.scheme == "https" || (plainHTTP && u.scheme == "http") else { return 0 }
            var req = URLRequest(url: u)
            if let token, !token.isEmpty { req.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization") }
            if let accept { req.setValue(accept, forHTTPHeaderField: "Accept") }
            let task = Get.session.dataTask(with: req)
            (Get.session.delegate as! Router).add(task, self)
            task.resume()
            done.wait()
            return status
        }
    }

    // Bearer realm="...",service="...",scope="..."
    static func fetchToken(_ challenge: String) -> String? {
        guard let b = challenge.range(of: "bearer", options: .caseInsensitive) else { return nil }
        var fields: [String: String] = [:]
        var s = challenge[b.upperBound...]
        while true {
            s = s.drop(while: { $0 == " " || $0 == "," })
            guard let eq = s.firstIndex(of: "="), s.index(after: eq) < s.endIndex, s[s.index(after: eq)] == "\"" else { break }
            let key = s[..<eq].lowercased()
            let vstart = s.index(eq, offsetBy: 2)
            guard let end = s[vstart...].firstIndex(of: "\"") else { break }
            fields[key] = String(s[vstart..<end])
            s = s[s.index(after: end)...]
        }
        guard let realm = fields["realm"], realm.hasPrefix("https://"), var u = URLComponents(string: realm) else { return nil }
        u.queryItems = [URLQueryItem(name: "service", value: fields["service"] ?? ""), URLQueryItem(name: "scope", value: fields["scope"] ?? "")]
        let g = Get(.memory)
        guard let url = u.url?.absoluteString, g.run(url, token: nil, accept: nil) == 200,
            let j = try? JSONSerialization.jsonObject(with: g.body) as? [String: Any],
            let t = (j["token"] as? String) ?? (j["access_token"] as? String),
            t.utf8.allSatisfy({ $0 >= 0x21 && $0 <= 0x7e }), t.utf8.count < 8192  // it goes into a header
        else { return nil }
        return t
    }

    // GET with a token obtained on the first 401, retried when the connection fails or the server errs
    final class Client {
        let ref: Store.Ref
        var token = ""
        var plain = false  // a loopback registry that did not answer HTTPS: plain HTTP from then on
        init(_ ref: Store.Ref) { self.ref = ref }

        func get(_ url: String, accept: String?, limit: UInt64? = nil, file: (() throws -> FileHandle)? = nil) throws -> Get {
            var g = Get(.memory)
            // HTTPS first; a registry on loopback that does not speak it is tried over HTTP, as Docker does
            func fetch(_ u: String) throws -> Int {
                g = Get(try file.map { .file(try $0()) } ?? .memory, limit: limit)
                g.plainHTTP = ref.loopback
                g.loopbackOnly = ref.loopback
                return g.run(u, token: token, accept: accept)
            }
            func address(_ u: String) -> String { plain && u.hasPrefix("https://") ? "http://" + u.dropFirst(8) : u }
            for attempt in 0..<4 {
                if attempt > 0 { sleep(UInt32(attempt * 2)) }
                var st = try fetch(address(url))
                if st == 0 && ref.loopback && !plain {
                    plain = true
                    st = try fetch(address(url))
                }
                if st != 0 && st < 500 && st != 429 { break }  // (429: the registry's rate limit; waiting helps)
            }
            if g.status == 401, let t = Registry.fetchToken(g.challenge) {
                token = t
                _ = try fetch(address(url))
            }
            return g
        }

        // a blob into blobs/sha256/<hex>, verified; nothing cached is trusted unverified
        // size: what the manifest declared; more than that is not read
        func blob(_ digest: String, size: UInt64?) throws -> String {
            guard Store.validDigest(digest) else { throw Failure("refusing digest \(digest.prefix(80))") }
            let dir = "\(Store.home)/blobs/sha256"
            Store.mkdirs(dir)
            let path = "\(dir)/\(digest.dropFirst(7))"
            unlink(path)
            let tmp = "\(path).part.\(getpid())"
            var opened: [FileHandle] = []
            defer { for h in opened { try? h.close() } }
            let g = try get("\(ref.base)/v2/\(ref.repo)/blobs/\(digest)", accept: nil, limit: size) {
                unlink(tmp)
                let fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0o600)
                if fd < 0 { throw Failure("\(tmp): \(String(cString: strerror(errno)))") }
                let h = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
                opened.append(h)
                return h
            }
            let got = Store.hex(g.hasher.finalize())
            if g.status != 200 || got != digest.dropFirst(7) {
                unlink(tmp)
                throw Failure("blob \(digest.prefix(19)): \(g.status != 200 ? "download failed" : "digest mismatch")")
            }
            if rename(tmp, path) != 0 { throw Failure("\(path): \(String(cString: strerror(errno)))") }
            return path
        }
    }

    // ---- layers: whiteouts first (they delete what lower layers put there), then the files
    static func applyLayer(_ blob: String, _ rootfs: String) throws {
        let list = Store.lines("/usr/bin/tar", ["-tf", blob])
        if list.status != 0 { throw Failure("layer refused (unreadable)") }
        var names: [String] = []
        for line in list.lines {
            var name = Substring(line)
            while name.hasPrefix("./") { name = name.dropFirst(2) }
            names.append(String(name))
            let base = name.split(separator: "/").last.map(String.init) ?? String(name)
            guard base.hasPrefix(".wh.") else { continue }
            let dir = name.dropLast(base.count)
            let opaque = base == ".wh..wh..opq"
            guard let target = Store.beneath(rootfs, dir + (opaque ? "." : String(base.dropFirst(4)))) else {
                throw Failure("layer refused (a whiteout outside the root)")
            }
            var st = stat()
            if opaque {  // the directory's lower contents go; find does not follow symlinks
                if lstat(target, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR { Store.run("/usr/bin/find", [target, "-mindepth", "1", "-delete"], quiet: true) }
            } else if lstat(target, &st) == 0 {
                Store.rmrf(target)  // rm removes a symlink itself, not what it points at
            }
        }
        // `tar -tvf` lines start with the entry's mode: devices (c, b) cannot be made without root
        let verbose = Store.lines("/usr/bin/tar", ["-tvf", blob])
        if verbose.status != 0 { throw Failure("layer refused (unreadable)") }
        let devices = verbose.lines.filter { $0.hasPrefix("c") || $0.hasPrefix("b") }.compactMap { $0.split(separator: " ").last.map(String.init) }
        var args = [
            "-xpf", blob, "-C", rootfs, "--no-same-owner", "--exclude", ".wh.*", "--exclude", "*/.wh.*",
        ]
        for d in devices { args += ["--exclude", d] }
        let r = Store.run("/usr/bin/tar", args)  // tar refuses entries escaping the root (absolute paths, "..", links)
        // tar clears setuid and setgid bits it cannot give their owner, and a clone of the root would
        // clear them anyway: they are read from the listing (in the same order as names)
        let special: [Int: mode_t] =
            verbose.lines.count == names.count
            ? Dictionary(uniqueKeysWithValues: verbose.lines.enumerated().compactMap { i, l in Self.specialBits(l).map { (i, $0) } }) : [:]
        // what this layer made unusable for the Mac user (a 0555 directory stops the next layer) is made
        // usable, with the image's mode recorded for the guest (CDockless's sys/identity.c, guest_mode)
        var last: [String: Int] = [:]  // a path the layer has twice is its last entry
        for (i, n) in names.enumerated() { last[n] = i }
        for (i, n) in names.enumerated() where last[n] == i {
            guard let p = Store.beneath(rootfs, n) else { continue }
            var st = stat()
            guard lstat(p, &st) == 0, (st.st_mode & S_IFMT) != S_IFLNK else { continue }
            let need: mode_t = (st.st_mode & S_IFMT) == S_IFDIR ? 0o700 : 0o600
            let bits = special[i] ?? 0
            if (st.st_mode & need) != need || bits != 0 {
                let v = String((st.st_mode & 0o7777) | bits, radix: 8)
                chmod(p, (st.st_mode & 0o1777) | need)  // first: an attribute takes write permission to set (set-ID bits tar kept: the guest's only)
                setxattr(p, "dev.tnayuki.dockless.mode", v, v.utf8.count, 0, XATTR_NOFOLLOW)
            } else if (st.st_mode & S_IFMT) == S_IFDIR {
                // a directory a lower layer had is updated in place, attributes and all (a file is made
                // anew): a mode recorded for it then is not this layer's
                removexattr(p, "dev.tnayuki.dockless.mode", XATTR_NOFOLLOW)
            }
        }
        if r != 0 { throw Failure("layer extraction failed (tar exit \(r))") }
    }

    // the setuid and setgid bits of a `tar -tv` line ("-rwsr-xr-x ..."), when it has any
    static func specialBits(_ line: String) -> mode_t? {
        let c = Array(line.prefix(10))
        guard c.count == 10, c[0] != "l" else { return nil }
        var m: mode_t = 0
        if c[3] == "s" || c[3] == "S" { m |= mode_t(S_ISUID) }
        if c[6] == "s" || c[6] == "S" { m |= mode_t(S_ISGID) }
        return m == 0 ? nil : m
    }

    // a descriptor's declared size, when it has a sane one
    static func size(_ desc: [String: Any]?) -> UInt64? {
        guard let n = desc?["size"] as? NSNumber, n.int64Value > 0 else { return nil }
        return UInt64(n.int64Value)
    }

    // ---- pull
    static let acceptAny =
        "application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json, "
        + "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json"

    // the image id (its config digest's hex), stored under i/ and named by refs/
    // what pulls that were killed left: i/<id>.tmp.<pid> and blobs/sha256/<hex>.part.<pid> of pids gone
    static func sweep() {
        for (dir, mark) in [("\(Store.home)/i", ".tmp."), ("\(Store.home)/blobs/sha256", ".part.")] {
            for name in (try? FileManager.default.contentsOfDirectory(atPath: dir)) ?? [] {
                guard let r = name.range(of: mark, options: .backwards), let pid = pid_t(name[r.upperBound...]) else { continue }
                if kill(pid, 0) != 0 && errno == ESRCH { Store.rmrf("\(dir)/\(name)") }
            }
        }
    }

    @discardableResult
    public static func pull(_ refstr: String) throws -> String {
        sweep()
        let ref = Store.Ref(refstr)
        let c = Client(ref)
        var g = try c.get("\(ref.base)/v2/\(ref.repo)/manifests/\(ref.tag)", accept: acceptAny)
        guard g.status == 200 else { throw Failure("\(refstr): manifest request failed (HTTP \(g.status))") }
        if ref.tag.hasPrefix("sha256:") && !(Store.validDigest(ref.tag) && Store.sha256(g.body) == ref.tag.dropFirst(7)) {
            throw Failure("\(refstr): manifest digest mismatch")
        }
        guard var m = try? JSONSerialization.jsonObject(with: g.body) as? [String: Any] else { throw Failure("\(refstr): unreadable manifest") }
        if let list = m["manifests"] as? [[String: Any]] {  // an index: pick linux/arm64
            let entry = list.first { e in
                let p = e["platform"] as? [String: Any]
                return p?["os"] as? String == "linux" && p?["architecture"] as? String == "arm64"
            }
            let pick = entry?["digest"] as? String
            guard let pick else {
                throw Failure("\(refstr) has no linux/arm64 image; dockless runs arm64 images only (run this one with a VM-based runtime)")
            }
            guard Store.validDigest(pick) else { throw Failure("\(refstr): bad manifest digest") }
            g = try c.get("\(ref.base)/v2/\(ref.repo)/manifests/\(pick)", accept: acceptAny, limit: Registry.size(entry))
            guard g.status == 200 else { throw Failure("\(refstr): manifest request failed (HTTP \(g.status))") }
            guard Store.sha256(g.body) == pick.dropFirst(7) else { throw Failure("\(refstr): manifest digest mismatch") }
            guard let mm = try? JSONSerialization.jsonObject(with: g.body) as? [String: Any] else { throw Failure("\(refstr): unreadable manifest") }
            m = mm
        }
        // the image is named after its config digest: the same image from two references is one
        let cfgDesc = m["config"] as? [String: Any]
        let cfg = cfgDesc?["digest"] as? String
        guard let cfg, Store.validDigest(cfg), let layers = m["layers"] as? [[String: Any]] else {
            throw Failure("\(refstr): manifest without a valid config or layers")
        }
        let digests = layers.map { $0["digest"] as? String }
        let sizes = layers.map { Registry.size($0) }
        guard digests.allSatisfy(Store.validDigest) else { throw Failure("\(refstr): bad layer digest") }
        let id = String(cfg.dropFirst(7))
        let dir = "\(Store.home)/i/\(id)"
        if !Store.exists("\(dir)/config.json") {
            let cfgBlob = try c.blob(cfg, size: Registry.size(cfgDesc))
            let tmp = "\(dir).tmp.\(getpid())"
            Store.rmrf(tmp)
            Store.mkdirs("\(tmp)/rootfs")
            chmod("\(tmp)/rootfs", 0o755)  // the image's / (mkdirs makes private directories)
            do {
                for (i, d) in digests.enumerated() {
                    warn("dockless: layer \(i + 1)/\(digests.count) \(d!.prefix(19))")
                    let lb = try c.blob(d!, size: sizes[i])
                    try applyLayer(lb, "\(tmp)/rootfs")
                    unlink(lb)  // unpacked: the compressed layer is not kept
                }
            } catch {
                Store.rmrf(tmp)
                throw error
            }
            try FileManager.default.copyItem(atPath: cfgBlob, toPath: "\(tmp)/config.json")
            Store.rmrf(dir)
            rename(tmp, dir)
        }
        Store.setRef(refstr, id)
        return id
    }

    // the image's directory, pulled first if it is not here
    static func image(_ ref: String) throws -> String {
        if let d = Store.imageDir(ref) { return d }
        try pull(ref)
        guard let d = Store.imageDir(ref) else { throw Failure("\(ref): no such image") }
        return d
    }
}
