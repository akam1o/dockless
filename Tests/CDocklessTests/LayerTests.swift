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

// the layers the extended attribute tests read: "one", a layer whose f (and h, its hard link) has PAX
// records of each kind, r, cap, cap2 and cap3 a security.capability, bsd bsdtar's pair of records for a
// name; "two" on it, r replaced and g added
private let securityDescriptor = Data([1, 0, 4, 0x80, 0, 0, 0, 0])
private let acl = Data([2, 0, 0, 0, 1, 0, 6, 0, 0xff, 0xff, 0xff, 0xff])  // (a POSIX ACL's header and an ACL_USER_OBJ entry)
private let fNames = ["user.bin", "user.empty", "user.sp ace", "user.dup"]
private let capRecords = pax([("SCHILY.xattr.security.capability", Data([1, 2, 3])), ("SCHILY.xattr.user.k", Data("k".utf8))])
private func xattrLayers(_ s: Store) throws {
    let first = tarBytes(
        [
            (
                "PaxHeader", "x",
                pax([
                    ("SCHILY.xattr.user.bin", Data([0x61, 0, 0x62, 0x0a, 0x63])), ("SCHILY.xattr.user.empty", Data()),
                    ("LIBARCHIVE.xattr.user.sp%20ace", Data("aGk=".utf8)), ("SCHILY.xattr.user.dup", Data("old".utf8)),
                    ("SCHILY.xattr.user.dup", Data("new".utf8)), ("SCHILY.xattr.com.apple.provenance", Data("mac".utf8)),
                    ("SCHILY.xattr.user." + String(repeating: "n", count: 251), Data("long".utf8)),
                    ("MSWINDOWS.fileattr", Data("32".utf8)), ("MSWINDOWS.rawsd", Data(securityDescriptor.base64EncodedString().utf8)),
                    ("LIBARCHIVE.creationtime", Data("1.5".utf8)), ("SCHILY.xattr.system.posix_acl_access", acl),
                    ("LIBARCHIVE.xattr.system.posix_acl_default", Data(acl.base64EncodedString().utf8)), ("SCHILY.xattr.system.other", Data("o".utf8)),
                ])
            ),
            ("f", "0", Data("x".utf8)),
            ("h", "1", Data()),
            ("PaxHeader", "x", pax([("SCHILY.xattr.security.capability", Data([1, 2, 3]))])),
            ("r", "0", Data("r".utf8)),
            ("plain", "0", Data()),
            ("PaxHeader", "x", pax([("SCHILY.xattr.user.root", Data("/".utf8))])), ("./", "5", Data()),
            ("PaxHeader", "x", pax([("SCHILY.xattr.user.dir", Data("d".utf8))])), ("d/", "5", Data()),
            ("PaxHeader", "x", pax([("SCHILY.xattr.trusted.t", Data("t".utf8)), ("SCHILY.xattr.user.u", Data("u".utf8))])), ("t", "0", Data()),
            (
                "PaxHeader", "x",
                pax([("LIBARCHIVE.xattr.user.a%3Db", Data("aGk=".utf8)), ("SCHILY.xattr.user.100%", Data("p".utf8)), ("LIBARCHIVE.creationtime", Data("-0.25".utf8))])
            ),
            ("n", "0", Data()),
            ("PaxHeader", "x", pax([("LIBARCHIVE.xattr.user.a%20b", Data("aGk=".utf8)), ("SCHILY.xattr.user.a%20b", Data("hi".utf8))])),
            ("bsd", "0", Data()),
            ("PaxHeader", "x", capRecords), ("cap", "0", Data("c".utf8)),
            ("PaxHeader", "x", capRecords), ("cap2", "0", Data("c".utf8)),
            ("PaxHeader", "x", capRecords), ("cap3", "0", Data("c".utf8)),
        ], links: ["h": "f"], modes: ["t": "0000600"])
    try first.write(to: URL(fileURLWithPath: s.base + "/first.tar"))
    try #require(s.importLayer(nil, s.base + "/first.tar", as: "one") == nil)
    try tarBytes([("r", "0", Data("again".utf8)), ("g", "0", Data())]).write(to: URL(fileURLWithPath: s.base + "/second.tar"))
    try #require(s.importLayer(s.chain("one"), s.base + "/second.tar", as: "two") == nil)
}
// getxattr (or lgetxattr: nr 9) and listxattr (llistxattr: 12) by path, as the guest calls them, into b
private func getx(_ box: Box, _ b: UnsafeMutableRawPointer, _ path: String, _ name: String, _ size: Int = 65536, nr: Int32 = 8) -> (Int64, [UInt8]) {
    let r = sys(nr, box.c(path), box.c(name), addr(b), UInt64(size))
    return (r, r > 0 && size > 0 ? Array(UnsafeRawBufferPointer(start: b, count: Int(r))) : [])
}
private func listx(_ box: Box, _ b: UnsafeMutableRawPointer, _ path: String, _ size: Int = 65536, nr: Int32 = 11) -> [String]? {
    let r = sys(nr, box.c(path), addr(b), UInt64(size))
    guard r >= 0 else { return nil }
    return String(decoding: UnsafeRawBufferPointer(start: b, count: Int(r)), as: UTF8.self).split(separator: "\0").map(String.init)
}
// a box whose root is a name store (as a container's), over chain
private func storeBox(_ chain: String) -> Box {
    let box = Box()
    _ = NS(dir: box.base)
    dkl_test_reset(box.base + "/store", box.priv)
    dkl_test_overlay_open(chain)
    return box
}

extension Engine {
    // a layer's extended attributes (PAX records) kept in the chain's table and read by the guest: getxattr,
    // lgetxattr, listxattr and the f- ones on an image file, as Linux answers them; NTFS metadata under
    // system.ntfs_*, asked for by name only; a hard link's the inode's; carried to the next layer's chain,
    // gone with an entry a later layer replaces; copied up into the store with the file
    @Test func imageExtendedAttributes() throws {
        let s = Store()
        try xattrLayers(s)
        let box = storeBox(s.chain("two"))
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let b = box.buf(65536)
        func get(_ path: String, _ name: String, _ size: Int = 65536, nr: Int32 = 8) -> (Int64, [UInt8]) { getx(box, b, path, name, size, nr: nr) }
        func list(_ path: String, _ size: Int = 65536) -> [String]? { listx(box, b, path, size) }
        #expect(get("/f", "user.bin") == (5, [0x61, 0, 0x62, 0x0a, 0x63]))
        #expect(get("/f", "user.bin", nr: 9).0 == 5)
        #expect(get("/f", "user.bin", 0).0 == 5)  // (size 0: the size wanted)
        #expect(get("/f", "user.bin", 2).0 == -34)  // ERANGE
        #expect(get("/f", "user.empty").0 == 0)
        #expect(get("/f", "user.sp ace") == (2, Array("hi".utf8)))
        #expect(get("/f", "user.dup") == (3, Array("new".utf8)))
        #expect(get("/f", "com.apple.provenance").0 == -61)  // (no Linux namespace: left out)
        // (POSIX ACLs and other system.* names, which nothing enforces nor the guest can remove: left out too)
        #expect(get("/f", "system.posix_acl_access").0 == -61 && get("/f", "system.posix_acl_default").0 == -61 && get("/f", "system.other").0 == -61)
        #expect(get("/f", "user.nope").0 == -61)  // ENODATA
        #expect(get("/f", "").0 == -34)
        #expect(get("/f", "system.ntfs_attrib") == (4, [32, 0, 0, 0]))
        #expect(get("/f", "system.ntfs_acl") == (Int64(securityDescriptor.count), Array(securityDescriptor)))
        let crtime = UInt64(11_644_473_601) * 10_000_000 + 5_000_000
        #expect(get("/f", "system.ntfs_crtime") == (8, withUnsafeBytes(of: crtime.littleEndian, Array.init)))
        #expect(list("/f") == fNames)
        #expect(list("/h") == fNames && get("/h", "user.dup").1 == Array("new".utf8))  // (a hard link: its inode's)
        #expect(sys(11, box.c("/f"), addr(b), 0) == Int64(fNames.joined(separator: "\0").utf8.count + 1))
        #expect(sys(11, box.c("/f"), addr(b), 4) == -34)
        #expect(list("/plain") == [] && get("/plain", "user.bin").0 == -61)
        #expect(list("/r") == [])  // (replaced by the second layer: its attributes went with it)
        #expect(list("/nope") == nil && get("/nope", "user.bin").0 == -2)

        let fd = box.open("/f")
        try #require(fd >= 65536)  // the image's file, read in place
        #expect(dkl_test_syscall_fds(10, 1, reg(fd), box.c("user.dup"), addr(b), 16, 0, 0) == 3)
        #expect(dkl_test_syscall_fds(13, 1, reg(fd), addr(b), 4096, 0, 0, 0) == Int64(fNames.joined(separator: "\0").utf8.count + 1))
        _ = sys_fd_close(fd)

        // the root's (the image's, the store's root having none), by path and through a descriptor
        #expect(get("/", "user.root") == (1, Array("/".utf8)) && list("/") == ["user.root"])
        let rootfd = box.open("/", 0o200000)
        try #require(rootfd >= 0)
        #expect(dkl_test_syscall_fds(10, 1, reg(rootfd), box.c("user.root"), addr(b), 16, 0, 0) == 1)
        _ = sys_fd_close(rootfd)
        // trusted.* for CAP_SYS_ADMIN only; a user.* value for one who may read the file
        #expect(list("/t") == ["trusted.t", "user.u"] && get("/t", "trusted.t").0 == 1 && get("/t", "user.u").0 == 1)
        // an image's directory removed and made again: the new one's (none), by path and through a descriptor
        #expect(list("/d") == ["user.dir"])
        #expect(sys(35, atFdcwd, box.c("/d"), 0x200) == 0 && sys(34, atFdcwd, box.c("/d"), 0o755) == 0)
        #expect(list("/d") == [])
        let dfd = box.open("/d", 0o200000)
        try #require(dfd >= 0)
        #expect(dkl_test_syscall_fds(13, 1, reg(dfd), addr(b), 4096, 0, 0, 0) == 0)
        _ = sys_fd_close(dfd)

        // a copy up keeps them: the store's from then on
        let held = box.open("/f")
        try #require(held >= 65536)
        defer { _ = sys_fd_close(held) }
        #expect(sys(53, atFdcwd, box.c("/f"), 0o600) == 0)  // fchmodat
        #expect(get("/f", "user.bin") == (5, [0x61, 0, 0x62, 0x0a, 0x63]))
        #expect(get("/f", "system.ntfs_attrib") == (4, [32, 0, 0, 0]))
        #expect(Set(list("/f") ?? []) == Set(fNames))
        let up = box.open("/f")
        try #require(up >= 0)
        #expect(dkl_test_syscall_fds(10, 1, reg(up), box.c("user.sp ace"), addr(b), 16, 0, 0) == 2)
        #expect(get("/dev/fd/\(held)", "user.dup") == (3, Array("new".utf8)))  // (the image's file opened before: its copy, by its host path)
        #expect(get("/dev/fd/\(up)", "user.sp ace") == (2, Array("hi".utf8)))  // (a store's file's descriptor: that file)
        _ = sys_fd_close(up)

        // bsdtar's pair of records for a name: the one the LIBARCHIVE record decoded alone
        #expect(list("/bsd") == ["user.a b"])
        // an O_PATH descriptor: EBADF
        let pfd = box.open("/plain", 0o10000000)
        try #require(pfd >= 65536)
        #expect(dkl_test_syscall_fds(13, 1, reg(pfd), addr(b), 4096, 0, 0, 0) == -9)
        #expect(dkl_test_syscall_fds(10, 1, reg(pfd), box.c("user.bin"), addr(b), 16, 0, 0) == -9)
        #expect(dkl_test_syscall_fds(7, 1, reg(pfd), box.c("user.bin"), addr(b), 1, 0, 0) == -9)
        #expect(dkl_test_syscall_fds(16, 1, reg(pfd), box.c("user.bin"), 0, 0, 0, 0) == -9)
        _ = sys_fd_close(pfd)

        // file capabilities: kept by a copy-up, gone with a write, a truncation or a chown (Linux's killpriv)
        let capHeld = box.open("/cap")  // (the image's file, opened before it is copied up and written)
        try #require(capHeld >= 65536)
        let w = box.open("/cap", 1)
        try #require(w >= 0)
        #expect(get("/cap", "security.capability").0 == 3)
        #expect(sys(64, reg(w), box.c("x"), 1) == 1)
        #expect(get("/cap", "security.capability").0 == -61 && get("/cap", "user.k").0 == 1)
        _ = sys_fd_close(w)
        // the image's file opened before: its copy's, the copy removed too
        #expect(sys(35, atFdcwd, box.c("/cap"), 0) == 0)
        #expect(dkl_test_syscall_fds(10, 1, reg(capHeld), box.c("security.capability"), addr(b), 16, 0, 0) == -61)
        #expect(dkl_test_syscall_fds(10, 1, reg(capHeld), box.c("user.k"), addr(b), 16, 0, 0) == 1)
        _ = sys_fd_close(capHeld)
        #expect(sys(45, box.c("/cap2"), 0) == 0 && get("/cap2", "security.capability").0 == -61)  // truncate
        #expect(sys(54, atFdcwd, box.c("/cap3"), 0, 0, 0) == 0 && get("/cap3", "security.capability").0 == -61)  // fchownat
        #expect(get("/cap3", "user.k").0 == 1)

        // another's ids, without CAP_SYS_ADMIN: no trusted.*, and t (0600, root's) not readable, by path nor
        // through a descriptor opened before (the image's file, the store's)
        let tfd = box.open("/t")
        let ffd = box.open("/f")
        try #require(tfd >= 65536 && ffd >= 0 && ffd < 65536)
        #expect(sys(147, 1000, 1000, 1000) == 0)  // setresuid
        #expect(list("/t") == ["user.u"] && get("/t", "trusted.t").0 == -61 && get("/t", "user.u").0 == -13)
        #expect(dkl_test_syscall_fds(10, 1, reg(tfd), box.c("user.u"), addr(b), 16, 0, 0) == -13)
        #expect(dkl_test_syscall_fds(10, 1, reg(ffd), box.c("user.bin"), addr(b), 16, 0, 0) == -13)
        #expect(dkl_test_syscall_fds(13, 1, reg(tfd), addr(b), 4096, 0, 0, 0) == 7)  // ("user.u": a listing needs no permission)
        _ = sys_fd_close(tfd)
        _ = sys_fd_close(ffd)
    }

    // more names than listxattr's 64 KB: E2BIG for one who sees them all (the size alone asked for: given),
    // only those seen counted (trusted.* not, without CAP_SYS_ADMIN); a commit writes them all
    @Test func manyExtendedAttributes() throws {
        let s = Store()
        let names = (0..<270).map { String(format: "user.%03d", $0) + String(repeating: "n", count: 246) }
        let hidden = (0..<270).map { String(format: "trusted.%03d", $0) + String(repeating: "n", count: 243) }
        let size = names.reduce(0) { $0 + $1.utf8.count + 1 }
        try tarBytes([
            ("PaxHeader", "x", pax(names.map { ("SCHILY.xattr." + $0, Data("v".utf8)) })), ("many", "0", Data()),
            ("PaxHeader", "x", pax(hidden.map { ("SCHILY.xattr." + $0, Data("v".utf8)) } + [("SCHILY.xattr.user.v", Data("v".utf8))])), ("hid", "0", Data()),
        ]).write(to: URL(fileURLWithPath: s.base + "/many.tar"))
        try #require(s.importLayer(nil, s.base + "/many.tar", as: "one") == nil)
        var diff = [CChar](repeating: 0, count: 65)
        var chain = [CChar](repeating: 0, count: 65)
        var err = [CChar](repeating: 0, count: 512)
        do {
            let box = storeBox(s.chain("one"))
            defer {
                dkl_test_overlay_close()
                dkl_root_destroy(box.base + "/store")
            }
            let b = box.buf(1 << 17)
            #expect(sys(11, box.c("/many"), addr(b), 0) == Int64(size))
            #expect(sys(11, box.c("/many"), addr(b), 65536) == -7 && sys(11, box.c("/many"), addr(b), 1 << 17) == -7)  // E2BIG
            #expect(sys(11, box.c("/many"), addr(b), 4096) == -34)  // ERANGE
            try #require(sys(53, atFdcwd, box.c("/many"), 0o600) == 0)  // (copied up)
            #expect(sys(11, box.c("/many"), addr(b), 0) == Int64(size))
            try #require(dkl_layer_commit(s.chain("one"), box.base + "/store", s.chains, &diff, &chain, &err, err.count) == 0, "\(text(err))")
        }
        let box = storeBox("\(s.chains)/\(text(chain))")
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let b = box.buf(65536)
        #expect(sys(11, box.c("/many"), addr(b), 0) == Int64(size))  // (the committed layer's: every name)
        #expect(getx(box, b, "/many", names[269]) == (1, Array("v".utf8)))
        #expect(sys(11, box.c("/hid"), addr(b), 65536) == -7)
        #expect(sys(147, 1000, 1000, 1000) == 0)  // setresuid
        #expect(listx(box, b, "/hid") == ["user.v"])
    }

    // an archive's "./" attributes extracted onto a container's root (docker cp to /): the root's own from then
    // on, beside the image root's, copied in first
    @Test func rootAttributesFromAnArchive() throws {
        let s = Store()
        try xattrLayers(s)
        let box = storeBox(s.chain("two"))
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let tar = s.base + "/root.tar"
        try tarBytes([("PaxHeader", "x", pax([("SCHILY.xattr.user.copied", Data("c".utf8))])), ("./", "5", Data())]).write(to: URL(fileURLWithPath: tar))
        var err = [CChar](repeating: 0, count: 512)
        try #require(dkl_store_put(s.chain("two"), box.base + "/store", "/", tar, -1, -1, -1, 1, &err, err.count) == 0, "\(text(err))")
        let b = box.buf(65536)
        #expect(Set(listx(box, b, "/") ?? []) == ["user.copied", "user.root"])
        #expect(getx(box, b, "/", "user.copied") == (1, Array("c".utf8)))
        #expect(sys(14, box.c("/"), box.c("user.copied")) == 0 && sys(14, box.c("/"), box.c("user.root")) == 0 && listx(box, b, "/") == [])
    }

    // an open directory removed keeps its inode, as Linux's does till the last close: its stat (a directory, no
    // link) and its extended attributes, read, set and removed through the descriptor. A store's directory; an
    // image's copied up through the descriptor; an image's copied up by its path after it was opened
    @Test func removedDirectoryExtendedAttributes() throws {
        let s = Store()
        try tarBytes([
            ("PaxHeader", "x", pax([("SCHILY.xattr.user.img", Data("i".utf8))])), ("a/", "5", Data()),
            ("PaxHeader", "x", pax([("SCHILY.xattr.user.img", Data("i".utf8))])), ("b/", "5", Data()),
        ]).write(to: URL(fileURLWithPath: s.base + "/dirs.tar"))
        try #require(s.importLayer(nil, s.base + "/dirs.tar", as: "one") == nil)
        let box = storeBox(s.chain("one"))
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let b = box.buf(65536)
        let st = box.buf(128)
        func fget(_ fd: Int32, _ name: String) -> Int64 { dkl_test_syscall_fds(10, 1, reg(fd), box.c(name), addr(b), 16, 0, 0) }
        func flist(_ fd: Int32) -> Set<String>? {
            let r = dkl_test_syscall_fds(13, 1, reg(fd), addr(b), 4096, 0, 0, 0)
            guard r >= 0 else { return nil }
            return Set(String(decoding: UnsafeRawBufferPointer(start: b, count: Int(r)), as: UTF8.self).split(separator: "\0").map(String.init))
        }
        func fset(_ fd: Int32, _ name: String) -> Int64 { dkl_test_syscall_fds(7, 1, reg(fd), box.c(name), box.c("v"), 1, 0, 0) }
        func fremove(_ fd: Int32, _ name: String) -> Int64 { dkl_test_syscall_fds(16, 1, reg(fd), box.c(name), 0, 0, 0, 0) }
        func fstat(_ fd: Int32) -> LinuxStat? { dkl_test_syscall_fds(80, 1, reg(fd), addr(st), 0, 0, 0, 0) == 0 ? LinuxStat(st) : nil }
        func removed(_ fd: Int32, _ path: String, before: Set<String>) throws {
            let was = try #require(fstat(fd))
            #expect(sys(35, atFdcwd, box.c(path), 0x200) == 0)  // rmdir
            let now = try #require(fstat(fd))
            #expect(now.mode == was.mode && now.ino == was.ino && now.nlink == 0, "\(path): \(now.mode) \(now.ino) \(now.nlink)")
            #expect(flist(fd) == before, "\(path)")
            #expect(fget(fd, "user.set") == 1, "\(path)")
            #expect(fset(fd, "user.after") == 0 && fget(fd, "user.after") == 1, "\(path)")
            #expect(fremove(fd, "user.set") == 0 && fget(fd, "user.set") == -61, "\(path)")
            #expect(flist(fd) == before.subtracting(["user.set"]).union(["user.after"]), "\(path)")
            _ = sys_fd_close(fd)
        }
        // the store's directory
        #expect(sys(34, atFdcwd, box.c("/sd"), 0o750) == 0)
        let sd = box.open("/sd", 0o200000)
        try #require(sd >= 65536)
        #expect(fset(sd, "user.set") == 0)
        try removed(sd, "/sd", before: ["user.set"])
        // the image's, copied up by fsetxattr through the descriptor
        let a = box.open("/a", 0o200000)
        try #require(a >= 65536)
        #expect(fset(a, "user.set") == 0)
        try removed(a, "/a", before: ["user.img", "user.set"])
        // the image's, opened before its path's setxattr copies it up
        let bd = box.open("/b", 0o200000)
        try #require(bd >= 65536)
        #expect(sys(5, box.c("/b"), box.c("user.set"), box.c("v"), 1, 0) == 0)
        try removed(bd, "/b", before: ["user.img", "user.set"])
    }

    // the guest's setxattr and removexattr in a store: an image's file copied up with its attributes, the new one
    // beside them (EEXIST, ENODATA by the flags); a store's directory's through its descriptor; trusted.* root's
    @Test func setExtendedAttributes() throws {
        let s = Store()
        try xattrLayers(s)
        let box = storeBox(s.chain("two"))
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let b = box.buf(65536)
        #expect(sys(5, box.c("/f"), box.c("user.new"), box.c("v"), 1, 0) == 0)
        #expect(Set(listx(box, b, "/f") ?? []) == Set(fNames + ["user.new"]))
        #expect(getx(box, b, "/f", "user.bin") == (5, [0x61, 0, 0x62, 0x0a, 0x63]))
        #expect(sys(5, box.c("/f"), box.c("user.new"), box.c("v"), 1, 1) == -17)  // XATTR_CREATE
        #expect(sys(5, box.c("/f"), box.c("user.none"), box.c("v"), 1, 2) == -61)  // XATTR_REPLACE
        #expect(sys(14, box.c("/f"), box.c("user.bin")) == 0 && sys(14, box.c("/f"), box.c("user.bin")) == -61)
        #expect(sys(5, box.c("/f"), box.c("trusted.x"), box.c("v"), 1, 0) == 0)
        #expect(sys(5, box.c("/f"), box.c("user."), box.c("v"), 1, 0) == -22)
        #expect(sys(5, box.c("/f"), box.c("other.x"), box.c("v"), 1, 0) == -95)
        #expect(sys(34, atFdcwd, box.c("/sd"), 0o755) == 0)
        let fd = box.open("/sd", 0o200000)  // O_DIRECTORY: the store's directory, a vfd
        defer { _ = sys_fd_close(fd) }
        #expect(dkl_test_syscall_fds(7, 1, reg(fd), box.c("user.dir"), box.c("d"), 1, 0, 0) == 0)  // fsetxattr
        #expect(getx(box, b, "/sd", "user.dir") == (1, Array("d".utf8)))
        #expect(dkl_test_syscall_fds(16, 1, reg(fd), box.c("user.dir"), 0, 0, 0, 0) == 0)  // fremovexattr
        #expect(listx(box, b, "/sd") == [])
        // the image's directory, through its descriptor: copied up first
        let dd = box.open("/d", 0o200000)
        defer { _ = sys_fd_close(dd) }
        #expect(dkl_test_syscall_fds(7, 1, reg(dd), box.c("user.more"), box.c("m"), 1, 0, 0) == 0)
        #expect(Set(listx(box, b, "/d") ?? []) == ["user.dir", "user.more"])
        // the root: the image's attributes copied in by the first change, its own after, none of them too; a
        // first change that fails copies nothing, nor marks the root
        func rootFlags() -> UInt32 {
            var st: OpaquePointer?
            var a = ns_attr()
            guard ns_open(box.base + "/store", 0, &st) == 0 else { return 0xffff_ffff }
            defer { ns_close(st) }
            return ns_getattr(st, 1, &a) == 0 ? a.flags : 0xffff_ffff
        }
        #expect(sys(14, box.c("/"), box.c("user.missing")) == -61 && sys(5, box.c("/"), box.c("user.none"), box.c("v"), 1, 2) == -61)
        #expect(sys(5, box.c("/"), box.c("user.root"), box.c("v"), 1, 1) == -17 && rootFlags() & UInt32(NS_XATTRS) == 0)
        #expect(sys(14, box.c("/"), box.c("user.root")) == 0 && listx(box, b, "/") == [] && rootFlags() & UInt32(NS_XATTRS) != 0)
        #expect(sys(14, box.c("/"), box.c("user.root")) == -61 && getx(box, b, "/", "user.root").0 == -61)
        #expect(sys(5, box.c("/"), box.c("user.r2"), box.c("v"), 1, 0) == 0 && listx(box, b, "/") == ["user.r2"])
    }

    // a stage's files archived (COPY --from's source, dkl_copy_tar): every attribute, as SCHILY.xattr records;
    // a container's for docker cp (dkl_store_tar): security.capability alone, as Docker's
    @Test func archivedExtendedAttributes() throws {
        let s = Store()
        try xattrLayers(s)
        func archive(_ write: (Int32) -> Int32) throws -> Data {
            let path = s.base + "/out-\(UUID().uuidString).tar"
            let fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0o600)
            try #require(fd >= 0)
            let r = write(fd)
            close(fd)
            try #require(r == 0)
            return try Data(contentsOf: URL(fileURLWithPath: path))
        }
        func has(_ d: Data, _ s: String) -> Bool { d.range(of: Data(s.utf8)) != nil }
        let copied = try archive { dkl_copy_tar(s.chain("two"), "/cap", "cap", $0, 0, nil, nil) }
        #expect(has(copied, "SCHILY.xattr.security.capability=\u{1}\u{2}\u{3}\n") && has(copied, "SCHILY.xattr.user.k=k\n"))
        let dir = try archive { dkl_copy_tar(s.chain("two"), "/d", "d", $0, 0, nil, nil) }
        #expect(has(dir, "SCHILY.xattr.user.dir=d\n"))
        let box = storeBox(s.chain("two"))
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let cp = try archive { dkl_store_tar(s.chain("two"), box.base + "/store", "/cap", "cap", $0) }
        #expect(has(cp, "SCHILY.xattr.security.capability=") && !has(cp, "user.k"))
        let v2: [UInt8] = [1, 0, 0, 2, 0, 0x20] + [UInt8](repeating: 0, count: 14)
        let value = box.buf(20)
        value.copyMemory(from: v2, byteCount: 20)
        #expect(sys(5, box.c("/plain"), box.c("security.capability"), addr(value), 20, 0) == 0)
        #expect(sys(5, box.c("/plain"), box.c("user.p"), box.c("p"), 1, 0) == 0)
        let stored = try archive { dkl_store_tar(s.chain("two"), box.base + "/store", "/plain", "plain", $0) }
        #expect(has(stored, "SCHILY.xattr.security.capability=") && !has(stored, "user.p"))
    }

    // a store's extended attributes made a layer (dkl_layer_commit: SCHILY.xattr records, the NTFS ones as
    // the MSWINDOWS and LIBARCHIVE records they came from) and read back from its chain
    @Test func committedExtendedAttributes() throws {
        let s = Store()
        try xattrLayers(s)
        var diff = [CChar](repeating: 0, count: 65)
        var chain = [CChar](repeating: 0, count: 65)
        var err = [CChar](repeating: 0, count: 512)
        do {
            let box = storeBox(s.chain("two"))
            defer {
                dkl_test_overlay_close()
                dkl_root_destroy(box.base + "/store")
            }
            try #require(sys(53, atFdcwd, box.c("/f"), 0o600) == 0 && sys(53, atFdcwd, box.c("/n"), 0o600) == 0)  // (copied up)
            try #require(dkl_layer_commit(s.chain("two"), box.base + "/store", s.chains, &diff, &chain, &err, err.count) == 0, "\(text(err))")
        }
        let box = storeBox("\(s.chains)/\(text(chain))")
        defer {
            dkl_test_overlay_close()
            dkl_root_destroy(box.base + "/store")
        }
        let b = box.buf(65536)
        #expect(box.stat("/f").map { $0.mode & 0o7777 } == 0o600)  // (the committed layer's f)
        #expect(Set(listx(box, b, "/f") ?? []) == Set(fNames))
        #expect(getx(box, b, "/f", "user.bin") == (5, [0x61, 0, 0x62, 0x0a, 0x63]))
        #expect(getx(box, b, "/f", "user.empty").0 == 0)
        #expect(getx(box, b, "/f", "system.ntfs_attrib") == (4, [32, 0, 0, 0]))
        #expect(getx(box, b, "/f", "system.ntfs_acl") == (Int64(securityDescriptor.count), Array(securityDescriptor)))
        let crtime = UInt64(11_644_473_601) * 10_000_000 + 5_000_000
        #expect(getx(box, b, "/f", "system.ntfs_crtime") == (8, withUnsafeBytes(of: crtime.littleEndian, Array.init)))
        // a name with "=" (a LIBARCHIVE record, the name escaped) and a creation time before 1970, as they were
        #expect(Set(listx(box, b, "/n") ?? []) == ["user.a=b", "user.100%"])
        #expect(getx(box, b, "/n", "user.a=b") == (2, Array("hi".utf8)) && getx(box, b, "/n", "user.100%") == (1, Array("p".utf8)))
        let before = UInt64(11_644_473_600) * 10_000_000 - 2_500_000
        #expect(getx(box, b, "/n", "system.ntfs_crtime") == (8, withUnsafeBytes(of: before.littleEndian, Array.init)))
    }
}

@Suite struct LayerTests {
    // an archive extracted into a store (docker cp, ADD) sets the attributes its records carry (a POSIX ACL not), the
    // directory itself's (".") too
    @Test func extractedExtendedAttributes() throws {
        let s = Store()
        let tar = tarBytes([
            ("PaxHeader", "x", pax([("SCHILY.xattr.user.top", Data("t".utf8))])), ("./", "5", Data()),
            (
                "PaxHeader", "x",
                pax([("SCHILY.xattr.user.a", Data("1".utf8)), ("SCHILY.xattr.trusted.b", Data("2".utf8)), ("SCHILY.xattr.system.posix_acl_access", acl)])
            ), ("f", "0", Data("x".utf8)),
        ])
        try tar.write(to: URL(fileURLWithPath: s.base + "/put.tar"))
        let dir = s.dir("vol")
        var st: OpaquePointer?
        try #require(ns_open(dir, 1, &st) == 0)
        ns_close(st)
        var err = [CChar](repeating: 0, count: 512)
        try #require(dkl_store_put(nil, dir, "/", s.base + "/put.tar", -1, -1, -1, 0, &err, err.count) == 0, "\(text(err))")
        try #require(ns_open(dir, 0, &st) == 0)
        defer { ns_close(st) }
        var f: UInt64 = 0
        try #require(ns_lookup(st, UInt64(NS_ROOT), "f", 1, &f) == 0)
        var v = [UInt8](repeating: 0, count: 16)
        #expect(ns_getxattr(st, UInt64(NS_ROOT), "user.top", &v, v.count) == 1 && v[0] == UInt8(ascii: "t"))
        #expect(ns_getxattr(st, f, "user.a", &v, v.count) == 1 && v[0] == UInt8(ascii: "1"))
        #expect(ns_getxattr(st, f, "trusted.b", &v, v.count) == 1 && v[0] == UInt8(ascii: "2"))
        #expect(ns_getxattr(st, f, "system.posix_acl_access", &v, v.count) == -61)  // (a POSIX ACL: not kept)
    }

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

// a tar of (name, type, data) entries as ustar has them, two zero blocks after (links: a link's target by its name)
private func tarBytes(_ entries: [(String, Character, Data)], links: [String: String] = [:], modes: [String: String] = [:]) -> Data {
    var out = Data()
    for (name, type, data) in entries {
        var h = [UInt8](repeating: 0, count: 512)
        func put(_ s: String, _ at: Int) { for (i, b) in s.utf8.enumerated() { h[at + i] = b } }
        put(name, 0)
        if let l = links[name] { put(l, 157) }
        put(modes[name] ?? (type == "5" ? "0000755" : "0000644"), 100)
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

// a PAX extended header's data: "len key=value\n" records, the value's bytes as they are
private func pax(_ records: [(String, Data)]) -> Data {
    var out = Data()
    for (k, v) in records {
        let body = 1 + k.utf8.count + 1 + v.count + 1  // " key=value\n"
        var len = body + 1
        while String(len).count + body > len { len += 1 }
        out += Data("\(len) \(k)=".utf8) + v + Data("\n".utf8)
    }
    return out
}
