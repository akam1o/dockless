// Images as layers (sys/index.c), without a VM: layer tars read in as they come (plain, gzip, zstd),
// whiteouts and opaque directories, links and modes; a stage's changes made a layer; a container's
// root of two layers read, written out and made present.
import CDockless
import CryptoKit
import Foundation
import Testing

/// a store of chains and layers in a new temporary directory, removed when it goes
private final class Store: @unchecked Sendable {
    let base: String
    var chains: String { base + "/chains" }
    init() {
        var tmpl = Array("/tmp/dockless-layers-XXXXXX".utf8CString)
        let t = mkdtemp(&tmpl).map { String(cString: $0) } ?? "/tmp/dockless-layers-\(getpid())"
        var real = [CChar](repeating: 0, count: Int(PATH_MAX))
        base = realpath(t, &real) != nil ? text(real) : t  // (dockless's attributes are set on paths without a link on the way: /tmp is one)
        mkdir(chains, 0o700)
    }
    deinit { try? FileManager.default.removeItem(atPath: base) }

    func dir(_ name: String) -> String {
        let d = "\(base)/\(name)"
        try? FileManager.default.createDirectory(atPath: d, withIntermediateDirectories: true)
        return d
    }
    // files under a new directory: path → text (nil: a directory), then the tar of it (pax, no Mac metadata)
    func tar(_ name: String, _ files: [(String, String?)], modes: [String: mode_t] = [:], links: [(String, String)] = [], symlinks: [(String, String)] = []) -> String {
        let d = dir(name)
        for (rel, text) in files {
            if let text {
                try? FileManager.default.createDirectory(atPath: ("\(d)/\(rel)" as NSString).deletingLastPathComponent, withIntermediateDirectories: true)
                try! text.write(toFile: "\(d)/\(rel)", atomically: false, encoding: .utf8)
            } else {
                try? FileManager.default.createDirectory(atPath: "\(d)/\(rel)", withIntermediateDirectories: true)
            }
        }
        for (name, target) in links { Darwin.link("\(d)/\(target)", "\(d)/\(name)") }
        for (name, target) in symlinks { symlink(target, "\(d)/\(name)") }
        for (rel, m) in modes { chmod("\(d)/\(rel)", m) }
        let out = "\(d).tar"
        run(
            "/usr/bin/tar",
            ["--format", "pax", "--no-mac-metadata", "--no-xattrs", "-cf", out, "-C", d] + ((try? FileManager.default.contentsOfDirectory(atPath: d)) ?? []).sorted())
        for (rel, _) in modes { chmod("\(d)/\(rel)", 0o755) }  // (so the directory can go)
        return out
    }
    func gzip(_ path: String) -> String {
        run("/usr/bin/gzip", ["-k", "-f", path])
        return path + ".gz"
    }
    // the layer on parent: nil, or the importer's error
    func importLayer(_ parent: String?, _ blob: String, diff: String? = nil, as name: String) -> String? {
        var err = [CChar](repeating: 0, count: 512)
        let d = diff ?? sha256(file: blob)
        return dkl_layer_import(parent, blob, d, "\(chains)/\(name)", &err, err.count) == 0 ? nil : text(err)
    }
    func chain(_ name: String) -> String { "\(chains)/\(name)" }
}

@discardableResult private func run(_ path: String, _ args: [String]) -> Int32 {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: path)
    p.arguments = args
    p.standardError = FileHandle.nullDevice
    try? p.run()
    p.waitUntilExit()
    return p.terminationStatus
}
private func sha256(file: String) -> String { SHA256.hash(data: FileManager.default.contents(atPath: file) ?? Data()).map { String(format: "%02x", $0) }.joined() }
private func text(_ b: [CChar]) -> String { String(decoding: b.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self) }
private func read(_ lower: String, _ path: String, upper: String = "") -> String? {
    var n = 0
    guard let p = dkl_layers_read(lower, upper, path, &n) else { return nil }
    defer { free(p) }
    return String(decoding: UnsafeRawBufferPointer(start: p, count: n), as: UTF8.self)
}
private func recorded(_ path: String, _ name: String = "dev.tnayuki.dockless.mode") -> String? {
    var b = [CChar](repeating: 0, count: 32)
    let n = getxattr(path, name, &b, b.count - 1, 0, XATTR_NOFOLLOW)
    return n > 0 ? String(decoding: b.prefix(n).map { UInt8(bitPattern: $0) }, as: UTF8.self) : nil
}
private func whiteout(_ path: String) {
    FileManager.default.createFile(atPath: path, contents: nil)
    chflags(path, UInt32(UF_OPAQUE))
}

extension Engine {
    @Test func spliceReadsAnImageFile() throws {
        let store = Store()
        let image = store.tar("image", [("data", "0123456789")])
        try #require(store.importLayer(nil, image, as: "base") == nil)
        let box = Box()
        dkl_test_overlay_open(store.chain("base"))
        defer { dkl_test_overlay_close() }
        let src = box.open("/data")
        try #require(src >= 65536)  // read directly from a layer
        defer { _ = sys_fd_close(src) }
        let (r, w) = pipePair(nonblocking: true)
        defer {
            close(r)
            close(w)
        }
        let off = box.buf(8)
        off.storeBytes(of: Int64(6), as: Int64.self)
        #expect(dkl_test_syscall_fds(76, 5, reg(src), 0, reg(w), 0, 2, 0) == 2)
        #expect(dkl_test_syscall_fds(76, 5, reg(src), addr(off), reg(w), 0, 2, 0) == 2)
        #expect(off.load(as: Int64.self) == 8)
        #expect(dkl_test_syscall_fds(76, 5, reg(src), 0, reg(w), 0, 2, 0) == 2)
        let data = box.buf(6)
        #expect(sys(63, reg(r), addr(data), 6) == 6 && cstring(data, 6) == "016723")
    }
}

@Suite struct LayerTests {
    @Test func exportReconstructsDiffWithoutDuplicatingFileBodies() throws {
        let s = Store()
        var bytes = Data(count: (1 << 20) + 17)
        bytes.withUnsafeMutableBytes { arc4random_buf($0.baseAddress!, $0.count) }
        let tar = tarBytes([("large", "0", bytes), (".wh.old", "0", Data()), ("empty", "0", Data()), ("small", "0", Data("tail".utf8))])
        let src = s.base + "/source.tar"
        try tar.write(to: URL(fileURLWithPath: src))
        let id = sha256(file: src)
        try #require(s.importLayer(nil, s.gzip(src), diff: id, as: "base") == nil)
        let metadata = s.base + "/tar-metadata/" + id
        let layer = s.base + "/layers/" + id
        let output = s.base + "/result.tar"
        let size = try Data(contentsOf: URL(fileURLWithPath: metadata)).count
        #expect(size < 4096)
        try #require(dkl_export_gzip(metadata, layer, id, output + ".gz") == 0)
        try #require(run("/usr/bin/gzip", ["-d", output + ".gz"]) == 0)
        #expect(sha256(file: output) == id)
        try Data().write(to: URL(fileURLWithPath: layer))
        #expect(dkl_export_gzip(metadata, layer, id, output + ".gz") != 0)
        #expect(!FileManager.default.fileExists(atPath: output + ".gz"))
    }

    @Test func directoriesRecreatedOverWhiteouts() throws {
        let s = Store()
        let image = s.tar("image", [("cp/old", "old"), ("build/old", "old"), ("merge/old", "old")])
        try #require(s.importLayer(nil, image, as: "base") == nil)
        let lower = s.chain("base")
        let upper = s.dir("upper")
        var store: OpaquePointer?
        try #require(ns_open(upper, 1, &store) == 0)
        defer { ns_close(store) }
        try #require(ns_whiteout(store, 1, "cp", 2) == 0)
        try #require(ns_whiteout(store, 1, "build", 5) == 0)
        let tar = s.tar("copy", [("cp/new", "new"), ("merge/new", "new")])
        var err = [CChar](repeating: 0, count: 512)
        try #require(dkl_store_put(lower, upper, "/", tar, -1, -1, -1, 0, &err, err.count) == 0, "\(text(err))")
        #expect(read(lower, "/cp/new", upper: upper) == "new")
        #expect(read(lower, "/cp/old", upper: upper) == nil)
        #expect(read(lower, "/merge/old", upper: upper) == "old")
        let stage = try #require(dkl_stage_open(lower, upper))
        defer { dkl_stage_close(stage) }
        #expect(dkl_stage_mkdir(stage, "/build", 0o755, -1, -1) == 0)
        #expect(read(lower, "/build/old", upper: upper) == nil)
    }

    @Test func layersAreReadInAsTheyCome() throws {
        let s = Store()
        let long = String(repeating: "d", count: 60) + "/" + String(repeating: "e", count: 60)
        let l1 = s.tar(
            "l1", [("etc/keep", "k"), ("gone/x", "x"), ("opq/old", "o"), ("ro/f", "f"), ("sudo", "s"), ("\(long)/file", "long")],
            modes: ["ro": 0o555, "sudo": 0o4755], links: [("etc/hard", "etc/keep")], symlinks: [("link", "/etc/keep")])
        #expect(s.importLayer(nil, l1, as: "c1") == nil)
        // a later layer, gzipped: whiteouts (a file, a directory's contents), and one of its own entries it
        // whites out too, which stays (OCI: a whiteout hides the layers below only)
        let l2dir = s.dir("l2")
        let l2 = s.tar("l2", [("opq/new", "n"), ("x", "here"), ("etc", nil)])
        for w in ["etc/.wh.keep", ".wh.gone", "opq/.wh..wh..opq", ".wh.x"] { FileManager.default.createFile(atPath: "\(l2dir)/\(w)", contents: nil) }
        run("/usr/bin/tar", ["--format", "pax", "--no-mac-metadata", "--no-xattrs", "-cf", l2, "-C", l2dir, "x", "opq", "etc", ".wh.gone", ".wh.x"])
        #expect(s.importLayer(s.chain("c1"), s.gzip(l2), diff: sha256(file: l2), as: "c2") == nil)
        let c2 = s.chain("c2")
        #expect(read(c2, "/etc/keep") == nil && read(c2, "/etc/hard") == "k")  // a link's other name stays
        #expect(read(c2, "/gone/x") == nil && dkl_layers_has(c2, "/gone") != 0)
        #expect(read(c2, "/opq/old") == nil && read(c2, "/opq/new") == "n")
        #expect(read(c2, "/x") == "here")
        #expect(read(c2, "/\(long)/file") == "long")
        #expect(read(s.chain("c1"), "/link") == "k" && read(c2, "/link") == nil)  // a link followed inside the image
        // written out, a file's two names are one file again
        let out1 = s.base + "/out1"
        #expect(dkl_layers_export(s.chain("c1"), "", "/etc", out1, 0) == 0)
        var k1 = stat()
        var h1 = stat()
        #expect(lstat("\(out1)/keep", &k1) == 0 && lstat("\(out1)/hard", &h1) == 0 && k1.st_ino == h1.st_ino)
        let blobs =
            dkl_layers_blobs(c2).map { p in
                defer { free(p) }
                return String(cString: p)
            } ?? ""
        #expect(blobs == "\(sha256(file: l1))\n\(sha256(file: l2))\n")
        // written out: modes only the guest has (a 0555 directory, setuid) recorded, not on the Mac's files
        let out = s.base + "/out"
        #expect(dkl_layers_export(c2, "", "/", out, 0) == 0)
        #expect(recorded("\(out)/ro") == "555" && recorded("\(out)/sudo") == "4755")
        var st = stat()
        #expect(lstat("\(out)/sudo", &st) == 0 && st.st_mode & 0o6000 == 0)
        // what is refused: a digest other than the tar's, a path out of the root, a malformed pax record
        #expect(s.importLayer(nil, l1, diff: String(repeating: "0", count: 64), as: "bad")?.contains("diff id") == true)
        let evil = s.dir("evil")
        FileManager.default.createFile(atPath: "\(evil)/f", contents: Data("e".utf8))
        run("/usr/bin/tar", ["--format", "ustar", "-cf", "\(evil).tar", "-C", evil, "-s", ",^f,../escape,", "f"])
        #expect(s.importLayer(nil, "\(evil).tar", as: "evil")?.contains("outside the root") == true)
        let bad = tarBytes([("PaxHeader", "x", Data("5 xxxxxxxxxxxxxxxxxxxxxxxx=yyyy\n".utf8)), ("f", "0", Data("hi".utf8))])
        try bad.write(to: URL(fileURLWithPath: "\(s.base)/badpax.tar"))
        #expect(s.importLayer(nil, "\(s.base)/badpax.tar", as: "badpax") == nil)  // (read past, not beyond)
        #expect(read(s.chain("badpax"), "/f") == "hi")
        // a tar cut inside a header, and one whose header's checksum is wrong: not a layer, whatever their digest
        let whole = tarBytes([("f", "0", Data("hi".utf8))])
        try whole.prefix(300).write(to: URL(fileURLWithPath: "\(s.base)/cut.tar"))
        #expect(s.importLayer(nil, "\(s.base)/cut.tar", as: "cut")?.contains("cut short") == true)
        var wrong = whole
        wrong[0] = UInt8(ascii: "g")
        try wrong.write(to: URL(fileURLWithPath: "\(s.base)/sum.tar"))
        #expect(s.importLayer(nil, "\(s.base)/sum.tar", as: "sum")?.contains("checksum") == true)
        // a gzip without its end: the tar inside whole, but the member cut short
        try whole.write(to: URL(fileURLWithPath: "\(s.base)/whole.tar"))
        let gz = try Data(contentsOf: URL(fileURLWithPath: s.gzip("\(s.base)/whole.tar")))
        try gz.prefix(gz.count - 8).write(to: URL(fileURLWithPath: "\(s.base)/cut.tar.gz"))
        #expect(s.importLayer(nil, "\(s.base)/cut.tar.gz", diff: sha256(file: "\(s.base)/whole.tar"), as: "cutgz") != nil)
    }

    // zstd layers: one frame, and frames one after another; decompressed as read, the digest the tar's
    @Test func zstdLayers() throws {
        let s = Store()
        let diff = "d3ecd4b4c2e13cda9ebd2cd686cead09033ef13dbed880b025b1f4501610260e"
        let one =
            "KLUv/aQAsAQA5AMAQsUQEaBvuDWtoAX9v7P1XaMBhGMKt9sT4RcXgwBflRN+aMrNDkzaNCnFHb190Z5e7uapnlY+gQs6yDslL8cJN5+Tmgd7FxUgEDMtwwP898/F2Kl4QD0UAP8AJ6tN1F8xBtcPVuVkzB6p4QGsMJ86QCW+BTYAEsQUwHjibwIAEHp9AAAAA0AAL+L269GXILV7o4OF9CBt"
        let two =
            "KLUv/QRYfQQAckYUGJC3GQNbW8LIb7xr0f9zNxH5W1LRd1UFZO31fCJExGMgGNKyVpAjISxkSyrUuhweGI3JPP9bWEBa1ghj1d8qliVazhw9OUJpNPF+VfR/hLEqFgD8434xBlQNZBsgM8DBNHxAAQBBACjgARrAgBqB3AaIvYttpuTmKAAAAxZWY8YM1QhWAHCsXIYnoAVwEQm7KLUv/QRYVAAAEHp6AQD7/znAAgIAEHptAAAQegACABwEeuFe6OAKB4Whzw=="
        for (name, b64) in [("one", one), ("two", two)] {
            let blob = "\(s.base)/\(name).zst"
            try Data(base64Encoded: b64)!.write(to: URL(fileURLWithPath: blob))
            #expect(s.importLayer(nil, blob, diff: diff, as: name) == nil)
            #expect(read(s.chain(name), "/etc/zstd.txt") == "read through zstd\n")
            #expect(read(s.chain(name), "/big")?.count == 300000)
        }
    }

    // a build stage's changes (its root over a chain) made a layer: whiteouts and opaque directories as
    // OCI has them, the guest's owner kept; the same changes, the same diff ID
    @Test func aStagesChangesBecomeALayer() throws {
        let s = Store()
        #expect(s.importLayer(nil, s.tar("base", [("etc/a", "a"), ("etc/b", "b"), ("var/old/x", "x")]), as: "base") == nil)
        let up = s.dir("upper")
        try FileManager.default.createDirectory(atPath: "\(up)/etc", withIntermediateDirectories: true)
        try "new".write(toFile: "\(up)/etc/new", atomically: false, encoding: .utf8)
        try "A".write(toFile: "\(up)/etc/a", atomically: false, encoding: .utf8)
        setxattr("\(up)/etc/a", "dev.tnayuki.dockless.owner", "1000:1000", 9, 0, XATTR_NOFOLLOW)
        whiteout("\(up)/etc/b")
        try FileManager.default.createDirectory(atPath: "\(up)/var/old", withIntermediateDirectories: true)
        chflags("\(up)/var/old", UInt32(UF_OPAQUE))
        try "y".write(toFile: "\(up)/var/old/y", atomically: false, encoding: .utf8)
        var err = [CChar](repeating: 0, count: 512)
        var diff = [CChar](repeating: 0, count: 65)
        var chain = [CChar](repeating: 0, count: 65)
        #expect(dkl_layer_commit(s.chain("base"), up, s.chains, &diff, &chain, &err, err.count) == 0)
        let c = s.chain(text(chain))
        #expect(read(c, "/etc/new") == "new" && read(c, "/etc/a") == "A" && read(c, "/etc/b") == nil)
        #expect(read(c, "/var/old/x") == nil && read(c, "/var/old/y") == "y")
        let out = s.base + "/out"
        #expect(dkl_layers_export(c, "", "/etc", out, 0) == 0 && recorded("\(out)/a", "dev.tnayuki.dockless.owner") == "1000:1000")
        var diff2 = [CChar](repeating: 0, count: 65)
        var chain2 = [CChar](repeating: 0, count: 65)
        #expect(dkl_layer_commit(s.chain("base"), up, s.chains, &diff2, &chain2, &err, err.count) == 0)
        #expect(text(diff) == text(diff2) && text(chain) == text(chain2) && text(diff).count == 64)
    }

    // a container's root of two layers, for the server: made present (its image's directories copied up),
    // written out merged (whiteouts and opaque directories honored)
    @Test func aRootOfTwoLayers() throws {
        let s = Store()
        #expect(s.importLayer(nil, s.tar("img", [("etc/a", "a"), ("etc/b", "b"), ("ro/f", "f"), ("opq/old", "o")], modes: ["ro": 0o555]), as: "img") == nil)
        let lower = s.chain("img")
        let up = s.dir("root")
        var out = [CChar](repeating: 0, count: Int(PATH_MAX))
        #expect(dkl_layers_up(lower, up, "/ro", 0, 0, &out, out.count) == 0 && text(out) == "\(up)/ro" && recorded("\(up)/ro") == "555")
        #expect(dkl_layers_up(lower, up, "/new/dir", 0, 1, &out, out.count) == 0 && FileManager.default.fileExists(atPath: "\(up)/new/dir"))
        #expect(dkl_layers_up(lower, up, "/nothing/here", 0, 0, &out, out.count) != 0)
        // the container wrote one file, removed another, and made /opq anew
        try FileManager.default.createDirectory(atPath: "\(up)/etc", withIntermediateDirectories: true)
        try "c".write(toFile: "\(up)/etc/c", atomically: false, encoding: .utf8)
        whiteout("\(up)/etc/b")
        try FileManager.default.createDirectory(atPath: "\(up)/opq", withIntermediateDirectories: true)
        chflags("\(up)/opq", UInt32(UF_OPAQUE))
        #expect(read(lower, "/etc/b", upper: up) == nil && read(lower, "/etc/a", upper: up) == "a" && read(lower, "/etc/c", upper: up) == "c")
        symlink("/etc/a", "\(up)/etc/link")  // (a link of the container's, followed into the image's file)
        #expect(read(lower, "/etc/link", upper: up) == "a" && read(lower, "/opq/old", upper: up) == nil)
        let etc = s.base + "/etc-out"
        #expect(dkl_layers_export(lower, up, "/etc", etc, 0) == 0)
        #expect(((try? FileManager.default.contentsOfDirectory(atPath: etc)) ?? []).sorted() == ["a", "c", "link"])
        #expect(dkl_layers_export(lower, up, "/opq/old", s.base + "/gone", 0) != 0)  // hidden by the opaque directory
        #expect(dkl_layers_up(lower, up, "/opq/old", 1, 0, &out, out.count) != 0)
        // a directory the container removed (a whiteout), made again for a WORKDIR: opaque, the image's below hidden
        try FileManager.default.removeItem(atPath: "\(up)/ro")  // (copied up above: removed, a whiteout in its place)
        whiteout("\(up)/ro")
        var ws = stat()
        #expect(lstat("\(up)/ro", &ws) == 0 && (ws.st_mode & S_IFMT) == S_IFREG && ws.st_flags & UInt32(UF_OPAQUE) != 0)
        #expect(dkl_layers_up(lower, up, "/ro/w", 0, 1, &out, out.count) == 0 && text(out) == "\(up)/ro/w")
        #expect(read(lower, "/ro/f", upper: up) == nil && FileManager.default.fileExists(atPath: "\(up)/ro/w"))
        let d0 = s.base + "/d0"
        #expect(dkl_layers_export(lower, up, "/etc", d0, 1) == 0 && ((try? FileManager.default.contentsOfDirectory(atPath: d0)) ?? []).isEmpty)
    }
}

// a tar of (name, type, data) entries as ustar has them, two zero blocks after
private func tarBytes(_ entries: [(String, Character, Data)]) -> Data {
    var out = Data()
    for (name, type, data) in entries {
        var h = [UInt8](repeating: 0, count: 512)
        func put(_ s: String, _ at: Int) { for (i, b) in s.utf8.enumerated() { h[at + i] = b } }
        put(name, 0)
        put("0000644", 100)
        put("0000000", 108)
        put("0000000", 116)
        put(String(format: "%011o", data.count), 124)
        put("00000000000", 136)
        h[156] = type.asciiValue!
        put("ustar", 257)
        put("00", 263)
        for i in 148..<156 { h[i] = 32 }
        put(String(format: "%06o", h.reduce(0) { $0 + Int($1) }), 148)
        h[154] = 0
        h[155] = 32
        out += h + data + Data(count: (512 - data.count % 512) % 512)
    }
    return out + Data(count: 1024)
}
