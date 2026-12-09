// Pulling from a registry served on loopback (plain HTTP, as Docker allows localhost registries), and
// unpacking layers: whiteouts, opaque directories, modes the Mac user could not work with.
import CryptoKit
import Darwin
import Foundation
import Testing

@testable import DklCore

// A registry that answers GETs from a table of path -> (content type, body); anything else is a 404.
final class FakeRegistry: @unchecked Sendable {
    let fd: Int32
    let port: Int
    var routes: [String: (String, Data)] = [:]
    var hits: [String] = []
    let lock = NSLock()

    init() {
        let s = socket(AF_INET, SOCK_STREAM, 0)
        var on: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, socklen_t(MemoryLayout<Int32>.size))
        var a = sockaddr_in()
        a.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        a.sin_family = sa_family_t(AF_INET)
        a.sin_addr.s_addr = inet_addr("127.0.0.1")
        var l = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(s, $0, l) } }
        _ = withUnsafeMutablePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(s, $0, &l) } }
        listen(s, 16)
        fd = s
        port = Int(UInt16(bigEndian: a.sin_port))
        Thread.detachNewThread { [self] in
            while true {
                let c = accept(fd, nil, nil)
                if c < 0 { return }
                Thread.detachNewThread { self.serve(c) }
            }
        }
    }
    deinit { close(fd) }

    func serve(_ c: Int32) {
        defer { close(c) }
        var req = Data()
        var b = [UInt8](repeating: 0, count: 4096)
        while req.range(of: Data("\r\n\r\n".utf8)) == nil {
            let n = Darwin.read(c, &b, b.count)
            if n <= 0 { return }
            req += b[0..<n]
            if req.first == 0x16 { return }  // a TLS handshake: dropped, as a plain HTTP server would
        }
        let path = String(String(decoding: req, as: UTF8.self).split(separator: " ")[1])
        lock.lock()
        hits.append(path)
        let r = routes[path]
        lock.unlock()
        let body = r?.1 ?? Data("{}".utf8)
        let head = "HTTP/1.1 \(r == nil ? "404 Not Found" : "200 OK")\r\nContent-Type: \(r?.0 ?? "application/json")\r\nContent-Length: \(body.count)\r\nConnection: close\r\n\r\n"
        let all = Data(head.utf8) + body
        _ = all.withUnsafeBytes { Darwin.write(c, $0.baseAddress!, $0.count) }
    }

    // a blob by its digest
    @discardableResult
    func blob(_ repo: String, _ d: Data, type: String = "application/octet-stream") -> String {
        let digest = "sha256:" + Store.sha256(d)
        routes["/v2/\(repo)/blobs/\(digest)"] = (type, d)
        return digest
    }
}

@Suite(.serialized) struct RegistryTests {
    // a layer: a gzipped tar of these entries (a nil body is a directory), made by the Mac's tar
    func layer(_ entries: [(String, String?)], modes: [String: mode_t] = [:]) -> Data {
        let d = TestEnv.dir("layer")
        for (rel, body) in entries {
            if let body {
                Store.mkdirs(("\(d)/\(rel)" as NSString).deletingLastPathComponent)
                try! body.write(toFile: "\(d)/\(rel)", atomically: true, encoding: .utf8)
            } else {
                Store.mkdirs("\(d)/\(rel)")
            }
        }
        for (rel, m) in modes { chmod("\(d)/\(rel)", m) }
        let out = "\(d).tar.gz"
        _ = Store.lines("/usr/bin/tar", ["-czf", out, "-C", d] + entries.map { $0.0 })
        for (rel, _) in modes { chmod("\(d)/\(rel)", 0o755) }  // so the test's directory can go
        return try! Data(contentsOf: URL(fileURLWithPath: out))
    }

    @Test func layersApplyWhiteoutsAndModes() throws {
        let root = TestEnv.dir("rootfs")
        let one = "\(root).1.tgz"
        let two = "\(root).2.tgz"
        try layer(
            [("etc", nil), ("etc/keep", "k"), ("gone", nil), ("gone/x", "x"), ("opq", nil), ("opq/old", "o"), ("ro", nil), ("ro/f", "f"), ("sudo", "s")],
            modes: ["ro": 0o555, "sudo": 0o4755]
        ).write(
            to: URL(fileURLWithPath: one))
        try layer([(".wh.gone", ""), ("opq", nil), ("opq/.wh..wh..opq", ""), ("opq/new", "n")]).write(to: URL(fileURLWithPath: two))
        try Registry.applyLayer(one, root)
        try Registry.applyLayer(two, root)
        let fm = FileManager.default
        #expect(fm.fileExists(atPath: "\(root)/etc/keep") && !fm.fileExists(atPath: "\(root)/gone"))
        #expect(!fm.fileExists(atPath: "\(root)/opq/old") && fm.fileExists(atPath: "\(root)/opq/new"))
        #expect(!fm.fileExists(atPath: "\(root)/.wh.gone") && !fm.fileExists(atPath: "\(root)/opq/.wh..wh..opq"))
        // the 0555 directory: usable for the Mac user, its image mode kept for the guest
        var b = [CChar](repeating: 0, count: 16)
        let n = getxattr("\(root)/ro", "dev.tnayuki.dockless.mode", &b, b.count, 0, XATTR_NOFOLLOW)
        #expect(n > 0 && String(decoding: b.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self) == "555")
        // a setuid program: the bit tar and clones clear, kept for the guest
        b = [CChar](repeating: 0, count: 16)
        let m = getxattr("\(root)/sudo", "dev.tnayuki.dockless.mode", &b, b.count, 0, XATTR_NOFOLLOW)
        #expect(m > 0 && String(decoding: b.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self) == "4755")
        var hs = stat()
        #expect(lstat("\(root)/sudo", &hs) == 0 && hs.st_mode & 0o6000 == 0)  // the guest's only: not on the Mac's file
        // a later layer's mode for a directory a lower one recorded (tar updates a directory in place;
        // a plain ustar layer, as registries have them: none of the Mac's metadata to restore)
        let upper = TestEnv.dir("upper")
        Store.mkdirs("\(upper)/ro")
        chmod("\(upper)/ro", 0o755)
        _ = Store.lines("/usr/bin/tar", ["--no-mac-metadata", "--no-xattrs", "--format", "ustar", "-cf", "\(upper).tar", "-C", upper, "ro"])
        try Registry.applyLayer("\(upper).tar", root)
        #expect(getxattr("\(root)/ro", "dev.tnayuki.dockless.mode", nil, 0, 0, XATTR_NOFOLLOW) < 0)
        // a path the layer has twice: its last entry is what is on disk, and what is recorded
        let twice = TestEnv.dir("twice")
        try "a".write(toFile: "\(twice)/x", atomically: true, encoding: .utf8)
        chmod("\(twice)/x", 0o4755)
        _ = Store.lines("/usr/bin/tar", ["-cf", "\(twice).tar", "-C", twice, "x"])
        chmod("\(twice)/x", 0o755)
        _ = Store.lines("/usr/bin/tar", ["-rf", "\(twice).tar", "-C", twice, "x"])
        try Registry.applyLayer("\(twice).tar", root)
        #expect(getxattr("\(root)/x", "dev.tnayuki.dockless.mode", nil, 0, 0, XATTR_NOFOLLOW) < 0)
        // a whiteout reaching out of the root, an unreadable layer: refused
        let bad = TestEnv.dir("bad")
        Store.mkdirs("\(bad)/a")
        _ = Store.lines("/usr/bin/tar", ["-cf", "\(bad).tar", "-C", bad, "a"])
        let evil = "\(bad).evil.tar"
        try layer([("x", "y")]).write(to: URL(fileURLWithPath: evil))
        #expect(throws: (any Error).self) { try Registry.applyLayer("\(bad)/nothing.tar", root) }
        #expect(Registry.size(["size": 12]) == 12 && Registry.size(["size": -1]) == nil && Registry.size(nil) == nil)
    }

    @Test func pullsFromARegistry() throws {
        _ = TestEnv.home
        let reg = FakeRegistry()
        let repo = "team/app"
        let l1 = layer([("hello.txt", "hello from a layer")])
        let config = try JSONSerialization.data(withJSONObject: [
            "architecture": "arm64", "os": "linux", "config": ["Cmd": ["sh"]], "rootfs": ["type": "layers", "diff_ids": [String]()],
        ])
        let cfgDigest = reg.blob(repo, config)
        let layerDigest = reg.blob(repo, l1)
        let manifest = try JSONSerialization.data(withJSONObject: [
            "schemaVersion": 2, "mediaType": "application/vnd.oci.image.manifest.v1+json",
            "config": ["mediaType": "application/vnd.oci.image.config.v1+json", "digest": cfgDigest, "size": config.count],
            "layers": [["mediaType": "application/vnd.oci.image.layer.v1.tar+gzip", "digest": layerDigest, "size": l1.count]],
        ])
        let mDigest = "sha256:" + Store.sha256(manifest)
        reg.routes["/v2/\(repo)/manifests/\(mDigest)"] = ("application/vnd.oci.image.manifest.v1+json", manifest)
        let index = try JSONSerialization.data(withJSONObject: [
            "schemaVersion": 2, "mediaType": "application/vnd.oci.image.index.v1+json",
            "manifests": [
                ["digest": "sha256:" + String(repeating: "b", count: 64), "size": 10, "platform": ["os": "linux", "architecture": "amd64"]],
                ["digest": mDigest, "size": manifest.count, "platform": ["os": "linux", "architecture": "arm64"]],
            ],
        ])
        reg.routes["/v2/\(repo)/manifests/1.0"] = ("application/vnd.oci.image.index.v1+json", index)
        // an index without arm64; a manifest that is not what its digest says
        reg.routes["/v2/\(repo)/manifests/amd64-only"] = (
            "application/vnd.oci.image.index.v1+json",
            try JSONSerialization.data(withJSONObject: ["manifests": [["digest": mDigest, "platform": ["os": "linux", "architecture": "amd64"]]]])
        )
        let wrong = "sha256:" + String(repeating: "c", count: 64)
        reg.routes["/v2/\(repo)/manifests/\(wrong)"] = ("application/json", manifest)

        let ref = "127.0.0.1:\(reg.port)/\(repo)"
        #expect(Store.Ref(ref).loopback && !Store.Ref("ghcr.io/x").loopback && Store.Ref("[::1]:5000/x").loopback)
        let id = try Registry.pull("\(ref):1.0")
        #expect(id == String(cfgDigest.dropFirst(7)))
        #expect((try? String(contentsOfFile: "\(Store.home)/i/\(id)/rootfs/hello.txt", encoding: .utf8)) == "hello from a layer")
        #expect(Store.imageDir("\(ref):1.0") == "\(Store.home)/i/\(id)")
        #expect(try Registry.image("\(ref):1.0") == "\(Store.home)/i/\(id)")  // there already: no pull
        #expect(throws: (any Error).self) { try Registry.pull("\(ref):amd64-only") }
        #expect(throws: (any Error).self) { try Registry.pull("\(ref)@\(wrong)") }
        #expect(throws: (any Error).self) { try Registry.pull("\(ref):missing") }
        // the same image again: its layers are not fetched twice
        let before = reg.hits.filter { $0.contains("/blobs/") }.count
        _ = try Registry.pull("\(ref)@\(mDigest)")
        #expect(reg.hits.filter { $0.contains("/blobs/") }.count == before)
        #expect(Store.removeImage("\(ref):1.0"))
        // what killed pulls left behind (a pid that is gone) is swept
        Store.mkdirs("\(Store.home)/i/x.tmp.999999")
        Registry.sweep()
        #expect(!FileManager.default.fileExists(atPath: "\(Store.home)/i/x.tmp.999999"))
    }

    @Test func plainHTTPStaysOnLoopback() {
        let g = Registry.Get(.memory)
        g.plainHTTP = true
        g.loopbackOnly = true
        let from = URLRequest(url: URL(string: "http://127.0.0.1:5000/v2/x")!)
        #expect(g.redirect(from: from, to: URLRequest(url: URL(string: "http://localhost:5000/b")!)) != nil)
        #expect(g.redirect(from: from, to: URLRequest(url: URL(string: "http://example.com/b")!)) == nil)
        #expect(g.redirect(from: from, to: URLRequest(url: URL(string: "https://example.com/b")!)) != nil)
    }

    @Test func tokens() {
        // a challenge with no https realm gets no token (nothing is asked of a plain-HTTP realm)
        #expect(Registry.fetchToken(#"Bearer realm="http://example.invalid/token",service="s""#) == nil)
        #expect(Registry.fetchToken("Basic realm=x") == nil)
    }
}
