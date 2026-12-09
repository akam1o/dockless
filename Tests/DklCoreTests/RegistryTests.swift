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

    @Test func descriptorSizes() {
        #expect(Registry.size(["size": 12]) == 12 && Registry.size(["size": -1]) == nil && Registry.size(nil) == nil)
    }

    @Test func pullsFromARegistry() throws {
        _ = TestEnv.home
        let reg = FakeRegistry()
        let repo = "team/app"
        let l1 = layer([("hello.txt", "hello from a layer")])
        // the diff ID: the uncompressed tar's digest
        let gz = TestEnv.dir("gz") + "/l.tar.gz"
        try l1.write(to: URL(fileURLWithPath: gz))
        let sum: String = Store.lines("/bin/sh", ["-c", "/usr/bin/gzip -dc '\(gz)' | /usr/bin/shasum -a 256"]).lines.first ?? ""
        let diff = "sha256:" + String(sum.prefix(64))
        let config = try JSONSerialization.data(withJSONObject: [
            "architecture": "arm64", "os": "linux", "config": ["Cmd": ["sh"]], "rootfs": ["type": "layers", "diff_ids": [diff]],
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
        // read in as a layer: its chain the image's, its contents read from it, no tree unpacked
        let lower = Store.lower(ofImage: "\(Store.home)/i/\(id)")
        #expect(lower == "\(Store.home)/chains/\(diff.dropFirst(7))" && !Store.exists("\(Store.home)/i/\(id)/rootfs"))
        #expect(Layers.read(lower: lower ?? "", upper: "", "/hello.txt") == "hello from a layer")
        #expect(Store.exists("\(Store.home)/layers/\(diff.dropFirst(7))"))
        #expect(!(((try? FileManager.default.contentsOfDirectory(atPath: "\(Store.home)/pins")) ?? []).contains { $0.contains("-pull.") }))  // (the pull's own: gone with it)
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
        #expect(!Store.exists("\(Store.home)/chains/\(diff.dropFirst(7))") && !Store.exists("\(Store.home)/layers/\(diff.dropFirst(7))"))  // swept
        // what killed pulls left behind (a pid that is gone) is swept
        Store.mkdirs("\(Store.home)/i/x.tmp.999999")
        Registry.sweep()
        #expect(!FileManager.default.fileExists(atPath: "\(Store.home)/i/x.tmp.999999"))
    }

    // two pulls at once of images sharing a layer (two builds, a build and the server): the layer's blob is
    // one file, fetched, read in and removed by one of them while the other waits; both images whole
    @Test func pullsAtOnceShareALayer() throws {
        _ = TestEnv.home
        let reg = FakeRegistry()
        let repo = "team/shared"
        func diffID(_ gz: Data) throws -> String {
            let f = TestEnv.dir("gz") + "/l.tar.gz"
            try gz.write(to: URL(fileURLWithPath: f))
            return "sha256:" + String((Store.lines("/bin/sh", ["-c", "/usr/bin/gzip -dc '\(f)' | /usr/bin/shasum -a 256"]).lines.first ?? "").prefix(64))
        }
        let shared = layer([("base.txt", "shared base")])
        var refs: [String] = []
        for name in ["one", "two"] {
            let own = layer([("\(name).txt", name)])
            let config = try JSONSerialization.data(withJSONObject: [
                "architecture": "arm64", "os": "linux", "config": ["Cmd": [name]], "rootfs": ["type": "layers", "diff_ids": [try diffID(shared), try diffID(own)]],
            ])
            let manifest = try JSONSerialization.data(withJSONObject: [
                "schemaVersion": 2, "mediaType": "application/vnd.oci.image.manifest.v1+json",
                "config": ["mediaType": "application/vnd.oci.image.config.v1+json", "digest": reg.blob(repo, config), "size": config.count],
                "layers": [
                    ["mediaType": "application/vnd.oci.image.layer.v1.tar+gzip", "digest": reg.blob(repo, shared), "size": shared.count],
                    ["mediaType": "application/vnd.oci.image.layer.v1.tar+gzip", "digest": reg.blob(repo, own), "size": own.count],
                ],
            ])
            reg.routes["/v2/\(repo)/manifests/\(name)"] = ("application/vnd.oci.image.manifest.v1+json", manifest)
            refs.append("127.0.0.1:\(reg.port)/\(repo):\(name)")
        }
        final class Out: @unchecked Sendable {
            let lock = NSLock()
            var ids: [String: String] = [:]
            var errors: [String] = []
        }
        let out = Out()
        DispatchQueue.concurrentPerform(iterations: 2) { k in
            do {
                let id = try Registry.pull(refs[k])
                out.lock.lock()
                out.ids[refs[k]] = id
                out.lock.unlock()
            } catch {
                out.lock.lock()
                out.errors.append("\(error)")
                out.lock.unlock()
            }
        }
        #expect(out.errors.isEmpty, "\(out.errors)")
        for (k, name) in ["one", "two"].enumerated() {
            let lower = Store.lower(ofImage: "\(Store.home)/i/\(out.ids[refs[k]] ?? "")") ?? ""
            #expect(Layers.read(lower: lower, upper: "", "/base.txt") == "shared base" && Layers.read(lower: lower, upper: "", "/\(name).txt") == name)
        }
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
