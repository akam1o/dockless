// sys/store.c: names as Linux keeps them (case and Unicode forms apart, 255 bytes), the inodes and their
// attributes in SQLite, a file's contents as a host file of its own; Linux's errors and link counts. A
// store touches none of the engine's globals: these run on their own, in parallel.
import CDockless
import Foundation
import SQLite3
import Testing

/// A store in a new temporary directory, removed with it.
final class NS: @unchecked Sendable {  // (one test uses it at a time; twoConnections makes its own)
    let dir: String
    let s: OpaquePointer

    init(dir given: String? = nil) {
        var d = given ?? ""
        if given == nil {
            var tmpl = Array("/tmp/dockless-ns-XXXXXX".utf8CString)
            d = mkdtemp(&tmpl).map { String(cString: $0) } ?? "/tmp/dockless-ns-\(getpid())"
        }
        dir = d
        var p: OpaquePointer?
        let r = ns_open(d + "/store", 1, &p)
        precondition(r == 0 && p != nil, "ns_open: \(r)")
        s = p!
    }
    deinit {
        ns_close(s)
        if dir.hasPrefix("/tmp/dockless-ns-") { try? FileManager.default.removeItem(atPath: dir) }
    }

    func look(_ parent: UInt64, _ name: String) -> (Int32, UInt64) {
        var ino: UInt64 = 0
        let r = name.withCString { ns_lookup(s, parent, $0, strlen($0), &ino) }
        return (r, ino)
    }
    @discardableResult func mkdir(_ parent: UInt64, _ name: String, mode: UInt32 = 0o755) -> (Int32, UInt64) {
        make(parent, name, mode: UInt32(S_IFDIR) | mode)
    }
    func make(_ parent: UInt64, _ name: String, mode: UInt32, data: UInt64 = 0, target: String? = nil) -> (Int32, UInt64) {
        var ino: UInt64 = 0
        let r = name.withCString { n in
            (target ?? "").withCString { t in
                ns_make(s, parent, n, strlen(n), mode, 0, 0, 0, data, target == nil ? nil : t, target == nil ? 0 : strlen(t), &ino)
            }
        }
        return (r, ino)
    }
    /// a regular file: its host file made first, as the engine makes one, then named
    @discardableResult func file(_ parent: UInt64, _ name: String, _ text: String = "") -> (Int32, UInt64) {
        var id: UInt64 = 0
        var path = [CChar](repeating: 0, count: 1200)
        precondition(ns_data_new(s, &id, &path, path.count) == 0)
        let h = str(path)
        FileManager.default.createFile(atPath: h, contents: Data(text.utf8))
        let r = make(parent, name, mode: UInt32(S_IFREG) | 0o644, data: id)
        if r.0 != 0 { Darwin.unlink(h) }
        return r
    }
    func attr(_ ino: UInt64) -> (Int32, ns_attr) {
        var a = ns_attr()
        let r = ns_getattr(s, ino, &a)
        return (r, a)
    }
    func dataPath(_ ino: UInt64) -> String {
        var path = [CChar](repeating: 0, count: 1200)
        ns_data_path(s, attr(ino).1.data, &path, path.count)
        return str(path)
    }
    /// a directory's names, as bytes (whiteouts as "-name")
    func names(_ dir: UInt64, whiteouts: Bool = false) -> [[UInt8]] {
        var out: UnsafeMutablePointer<ns_dent>?
        var n: Int32 = 0
        guard ns_list(s, dir, whiteouts ? 1 : 0, &out, &n) == 0 else { return [] }
        defer { free(out) }
        return (0..<Int(n)).map { i in
            let d = out![i]
            let name = withUnsafeBytes(of: d.name) { Array($0.prefix(Int(d.len))) }
            return d.ino == 0 ? Array("-".utf8) + name : name
        }
    }
    func unlink(_ parent: UInt64, _ name: String, dir: Bool = false, whiteout: Bool = false) -> Int32 {
        name.withCString { ns_unlink(s, parent, $0, strlen($0), dir ? 1 : 0, whiteout ? 1 : 0) }
    }
    func rename(_ p1: UInt64, _ n1: String, _ p2: UInt64, _ n2: String, _ fl: UInt32 = 0) -> Int32 {
        n1.withCString { a in n2.withCString { b in ns_rename(s, p1, a, strlen(a), p2, b, strlen(b), fl) } }
    }
    func link(_ ino: UInt64, _ parent: UInt64, _ name: String) -> Int32 {
        name.withCString { ns_link(s, ino, parent, $0, strlen($0)) }
    }
}

private func bytes(_ s: String) -> [UInt8] { Array(s.utf8) }
private let root = UInt64(NS_ROOT)

@Suite struct NameStoreTests {
    @Test func aStoreHasItsOwnApplicationID() throws {
        let t = NS()
        try String(repeating: "x", count: 100).write(toFile: t.dir + "/names.db", atomically: false, encoding: .utf8)
        #expect(ns_is_store(t.dir) == 0)
        #expect(ns_is_store(t.dir + "/store") == 1)
    }

    @Test func aNewStoreHasAnEmptyRoot() {
        let t = NS()
        let (r, a) = t.attr(root)
        #expect(r == 0)
        #expect(a.mode == UInt32(S_IFDIR) | 0o755)
        #expect(a.nlink == 2)
        #expect(t.names(root).isEmpty)
        #expect(ns_is_store(t.dir + "/store") == 1)
        var p: OpaquePointer?
        #expect(ns_open(t.dir + "/none", 0, &p) == -2)  // not a store, not made
        #expect(ns_open(t.dir + "/store", 0, &p) == 0)  // the same one, again
        ns_close(p)
    }

    @Test func namesThatDifferOnlyInCaseOrUnicodeFormStayApart() {
        let t = NS()
        let names = ["A", "a", "caf\u{e9}", "cafe\u{301}", "xt_CONNMARK.h", "xt_connmark.h", "\u{c9}", "\u{e9}"]
        var inos = Set<UInt64>()
        for n in names {
            let (r, ino) = t.file(root, n, n)
            #expect(r == 0, "\(n)")
            inos.insert(ino)
        }
        #expect(inos.count == names.count)
        #expect(Set(t.names(root)) == Set(names.map(bytes)))  // the bytes as given: no case or form folded
        for n in names {
            let (r, ino) = t.look(root, n)
            #expect(r == 0)
            #expect(try! String(contentsOfFile: t.dataPath(ino), encoding: .utf8) == n)
        }
        #expect(t.look(root, "XT_CONNMARK.H").0 == -2)
    }

    @Test func namesUpTo255Bytes() {
        let t = NS()
        #expect(t.file(root, String(repeating: "x", count: 255)).0 == 0)
        #expect(t.file(root, String(repeating: "\u{3042}", count: 85)).0 == 0)  // 255 bytes, 85 characters
        #expect(t.file(root, String(repeating: "y", count: 256)).0 == -36)  // ENAMETOOLONG
        #expect(t.file(root, String(repeating: "\u{3042}", count: 86)).0 == -36)
        #expect(t.file(root, "").0 == -2)
        for bad in [".", "..", "a/b"] { #expect(t.file(root, bad).0 == -22, "\(bad)") }
        #expect(t.names(root).count == 2)
    }

    @Test func aFilesContentsAreItsHostFile() {
        let t = NS()
        let (r, ino) = t.file(root, "f", "hello")
        #expect(r == 0)
        let (ar, a) = t.attr(ino)
        #expect(ar == 0)
        #expect(a.size == 5)
        #expect(a.nlink == 1)
        #expect(a.mode == UInt32(S_IFREG) | 0o644)
        let h = t.dataPath(ino)
        #expect(h.hasPrefix(t.dir + "/store/data/"))
        // a write to the host file is the file's: its size and mtime
        let fd = open(h, O_WRONLY | O_APPEND)
        _ = write(fd, " world", 6)
        close(fd)
        #expect(t.attr(ino).1.size == 11)
        #expect(t.file(root, "f").0 == -17)  // EEXIST
    }

    @Test func hardLinksCountTheirNames() {
        let t = NS()
        let (_, ino) = t.file(root, "a", "x")
        let (_, d) = t.mkdir(root, "d")
        #expect(t.link(ino, d, "b") == 0)
        #expect(t.attr(ino).1.nlink == 2)
        #expect(t.look(d, "b").1 == ino)
        #expect(t.link(d, root, "dlink") == -1)  // a directory: EPERM
        #expect(t.link(ino, root, "a") == -17)
        let h = t.dataPath(ino)
        #expect(t.unlink(root, "a") == 0)
        #expect(t.attr(ino).1.nlink == 1)
        #expect(access(h, F_OK) == 0)  // the other name still has it
        #expect(t.unlink(d, "b") == 0)
        #expect(access(h, F_OK) != 0)  // the last name gone: its host file too
        // the inode stays (a descriptor may still use it) until a collection
        let (r, a) = t.attr(ino)
        #expect(r == 0 && a.nlink == 0)
        #expect(t.link(ino, root, "again") == -2)
        #expect(ns_gc(t.s) >= 0)
        #expect(t.attr(ino).0 == -2)
    }

    @Test func unlinkAndRmdirRefuseAsLinuxDoes() {
        let t = NS()
        let (_, d) = t.mkdir(root, "d")
        t.file(d, "f")
        t.file(root, "g")
        #expect(t.unlink(root, "d") == -21)  // EISDIR
        #expect(t.unlink(root, "g", dir: true) == -20)  // ENOTDIR
        #expect(t.unlink(root, "d", dir: true) == -39)  // ENOTEMPTY
        #expect(t.unlink(root, "none") == -2)
        #expect(t.attr(root).1.nlink == 3)
        #expect(t.unlink(d, "f") == 0)
        #expect(t.unlink(root, "d", dir: true) == 0)
        #expect(t.attr(root).1.nlink == 2)
        #expect(t.attr(d).1.nlink == 0)
        #expect(t.file(d, "late").0 == -2)  // nothing new in a removed directory
    }

    @Test func aDirectorysLinkCountIsTwoAndItsSubdirectories() {
        let t = NS()
        let (_, a) = t.mkdir(root, "a")
        let (_, b) = t.mkdir(a, "b")
        t.mkdir(a, "c")
        t.file(a, "f")
        #expect(t.attr(a).1.nlink == 4)
        #expect(t.attr(root).1.nlink == 3)
        #expect(t.rename(a, "b", root, "b") == 0)
        #expect(t.attr(a).1.nlink == 3)
        #expect(t.attr(root).1.nlink == 4)
        #expect(t.attr(b).1.parent == root)
    }

    @Test func renamesAsRename2Does() {
        let t = NS()
        let (_, f) = t.file(root, "f", "1")
        let (_, g) = t.file(root, "g", "2")
        let gh = t.dataPath(g)
        #expect(t.rename(root, "f", root, "g", UInt32(NS_NOREPLACE)) == -17)
        #expect(t.rename(root, "f", root, "g") == 0)  // g replaced: its host file gone
        #expect(t.look(root, "g").1 == f)
        #expect(t.look(root, "f").0 == -2)
        #expect(access(gh, F_OK) != 0)
        #expect(t.rename(root, "f", root, "h") == -2)
        // directories: over a file, a file over one, over a full one, into itself
        let (_, d) = t.mkdir(root, "d")
        let (_, e) = t.mkdir(root, "e")
        t.file(e, "x")
        let (_, sub) = t.mkdir(d, "sub")
        #expect(t.rename(root, "d", root, "g") == -20)
        #expect(t.rename(root, "g", root, "d") == -21)
        #expect(t.rename(root, "d", root, "e") == -39)
        #expect(t.rename(root, "d", sub, "d2") == -22)  // EINVAL
        #expect(t.rename(root, "d", d, "d2") == -22)
        let (_, empty) = t.mkdir(root, "empty")
        #expect(t.rename(root, "d", root, "empty") == 0)  // over an empty one
        #expect(t.look(root, "empty").1 == d)
        #expect(t.attr(empty).1.nlink == 0)
        // the same file under both names: nothing happens
        #expect(t.link(f, root, "f2") == 0)
        #expect(t.rename(root, "g", root, "f2") == 0)
        #expect(t.look(root, "g").1 == f && t.look(root, "f2").1 == f)
    }

    @Test func anExchangeSwapsTwoNames() {
        let t = NS()
        let (_, d) = t.mkdir(root, "d")
        let (_, f) = t.file(root, "f")
        let (_, inner) = t.mkdir(d, "inner")
        #expect(t.rename(root, "f", d, "inner", UInt32(NS_EXCHANGE)) == 0)
        #expect(t.look(root, "f").1 == inner)
        #expect(t.look(d, "inner").1 == f)
        #expect(t.attr(inner).1.parent == root)
        #expect(t.attr(d).1.nlink == 2)  // its directory left it
        #expect(t.attr(root).1.nlink == 4)  // and came here (d, and inner as f)
        #expect(t.rename(root, "f", root, "none", UInt32(NS_EXCHANGE)) == -2)
        #expect(t.rename(root, "f", d, "inner", UInt32(NS_EXCHANGE | NS_NOREPLACE)) == -22)
        #expect(t.rename(root, "d", root, "f", UInt32(NS_EXCHANGE)) == 0)  // two directories at one level
        #expect(t.rename(root, "f", inner, "x", UInt32(NS_EXCHANGE)) == -2)
    }

    @Test func whiteoutsHideAndGiveWay() {
        let t = NS()
        t.file(root, "w")
        #expect(t.unlink(root, "w", whiteout: true) == 0)
        #expect(t.look(root, "w").0 == 1)
        #expect(t.names(root).isEmpty)
        #expect(t.names(root, whiteouts: true) == [bytes("-w")])
        #expect(t.file(root, "w", "new").0 == 0)  // a new file takes the whiteout's place
        #expect(t.look(root, "w").0 == 0)
        // a rename leaving one behind
        #expect(t.rename(root, "w", root, "v", UInt32(NS_WHITEOUT)) == 0)
        #expect(t.look(root, "w").0 == 1)
        #expect(t.look(root, "v").0 == 0)
        // a directory holding only whiteouts is empty, and they go with it
        let (_, d) = t.mkdir(root, "d")
        t.file(d, "x")
        #expect(t.unlink(d, "x", whiteout: true) == 0)
        #expect(t.unlink(root, "d", dir: true) == 0)
        #expect(t.names(d, whiteouts: true).isEmpty)  // (its whiteouts went with it)
        let (r, ino) = t.mkdir(root, "opaque")
        #expect(r == 0 && ns_set_flags(t.s, ino, UInt32(NS_OPAQUE)) == 0)
        #expect(t.attr(ino).1.flags == UInt32(NS_OPAQUE))
    }

    // the overlay's own: a whiteout where nothing is (none over an entry), taken away; every whiteout below a
    // directory moved dropped; a path of an inode from its names
    @Test func whiteoutsOfTheOverlayAndPaths() {
        let t = NS()
        #expect("w".withCString { ns_whiteout(t.s, root, $0, 1) } == 0)
        #expect(t.look(root, "w").0 == 1)
        #expect("w".withCString { ns_whiteout(t.s, root, $0, 1) } == 0)  // (one there: nothing to do)
        t.file(root, "f")
        #expect("f".withCString { ns_whiteout(t.s, root, $0, 1) } == -17)
        #expect("f".withCString { ns_unwhite(t.s, root, $0, 1) } == 0 && t.look(root, "f").0 == 0)  // (an entry: left as it is)
        #expect("w".withCString { ns_unwhite(t.s, root, $0, 1) } == 0 && t.look(root, "w").0 == -2)
        let (_, a) = t.mkdir(root, "a")
        let (_, b) = t.mkdir(a, "b")
        let (_, f) = t.file(b, "file")
        for (d, n) in [(a, "x"), (b, "y"), (root, "z")] { _ = n.withCString { ns_whiteout(t.s, d, $0, 1) } }
        #expect(ns_drop_whiteouts(t.s, a) == 0)
        #expect(t.look(a, "x").0 == -2 && t.look(b, "y").0 == -2 && t.look(root, "z").0 == 1)  // (only below a)
        var out = [CChar](repeating: 0, count: 4096)
        #expect(ns_path(t.s, f, &out, out.count) == 9 && str(out) == "/a/b/file")
        #expect(ns_path(t.s, 1, &out, out.count) == 1 && str(out) == "/")
        #expect(t.unlink(b, "file") == 0 && ns_path(t.s, f, &out, out.count) == -2)  // (no name now)
    }

    // a symlink's size is its target's length, a directory's 4096 (as ext4's small one)
    @Test func sizesAsLinuxGivesThem() {
        let t = NS()
        let (_, l) = t.make(root, "l", mode: UInt32(S_IFLNK) | 0o777, target: "../somewhere")
        let (_, d) = t.mkdir(root, "d")
        #expect(t.attr(l).1.size == 12 && t.attr(d).1.size == 4096)
    }

    @Test func symlinksKeepTheirTargetAsWritten() {
        let t = NS()
        let (r, l) = t.make(root, "l", mode: UInt32(S_IFLNK) | 0o777, target: "../Foo/caf\u{e9}")
        #expect(r == 0)
        var buf = [CChar](repeating: 0, count: 100)
        let n = ns_readlink(t.s, l, &buf, buf.count)
        #expect(n == Int64("../Foo/caf\u{e9}".utf8.count))
        #expect(String(decoding: buf.prefix(Int(n)).map { UInt8(bitPattern: $0) }, as: UTF8.self) == "../Foo/caf\u{e9}")
        let (_, f) = t.file(root, "f")
        #expect(ns_readlink(t.s, f, &buf, buf.count) == -22)
        #expect(t.make(root, "empty", mode: UInt32(S_IFLNK) | 0o777, target: "").0 == -2)
    }

    @Test func attributesAsLinuxRecordsThem() {
        let t = NS()
        let (_, d) = t.mkdir(root, "d")
        let before = t.attr(d).1
        usleep(2000)
        #expect(ns_chmod(t.s, d, 0o4711 | UInt32(S_IFREG)) == 0)  // the type stays
        #expect(t.attr(d).1.mode == UInt32(S_IFDIR) | 0o4711)
        #expect(t.attr(d).1.ctime > before.ctime)
        #expect(ns_chown(t.s, d, 1000, 100) == 0)
        #expect(t.attr(d).1.uid == 1000 && t.attr(d).1.gid == 100)
        #expect(ns_utimes(t.s, d, 1_000_000_000, 2_000_000_000) == 0)
        #expect(t.attr(d).1.atime == 1_000_000_000 && t.attr(d).1.mtime == 2_000_000_000)
        #expect(ns_chmod(t.s, 999, 0o644) == -2)
        // a directory's times move with what it holds
        let m = t.attr(root).1.mtime
        usleep(2000)
        t.file(root, "f")
        #expect(t.attr(root).1.mtime > m)
    }

    @Test func extendedAttributesWithinLinuxsLimits() {
        let t = NS()
        let (_, f) = t.file(root, "f")
        let v = Array("value".utf8)
        #expect(ns_setxattr(t.s, f, "user.a", v, v.count, 0) == 0)
        #expect(ns_setxattr(t.s, f, "user.a", v, v.count, 1) == -17)  // XATTR_CREATE
        #expect(ns_setxattr(t.s, f, "user.b", v, v.count, 2) == -61)  // XATTR_REPLACE
        #expect(ns_getxattr(t.s, f, "user.a", nil, 0) == 5)
        var out = [UInt8](repeating: 0, count: 16)
        #expect(ns_getxattr(t.s, f, "user.a", &out, 16) == 5)
        #expect(Array(out.prefix(5)) == v)
        #expect(ns_getxattr(t.s, f, "user.a", &out, 2) == -34)  // ERANGE
        #expect(ns_getxattr(t.s, f, "user.none", &out, 16) == -61)
        let big = [UInt8](repeating: 1, count: 65537)
        #expect(ns_setxattr(t.s, f, "user.big", big, big.count, 0) == -7)  // E2BIG
        #expect(ns_setxattr(t.s, f, "security.capability", v, v.count, 0) == 0)
        var list = [CChar](repeating: 0, count: 64)
        let n = ns_listxattr(t.s, f, &list, list.count)
        #expect(n == Int64("security.capability\0user.a\0".utf8.count))
        #expect(ns_listxattr(t.s, f, nil, 0) == n)
        #expect(ns_removexattr(t.s, f, "user.a") == 0)
        #expect(ns_removexattr(t.s, f, "user.a") == -61)
    }

    @Test func collectionUsesAnIndexAfterReopeningAnOlderStore() throws {
        let t = NS()
        for i in 0..<32 { t.mkdir(root, "dir-\(i)") }
        var db: OpaquePointer?
        try #require(sqlite3_open(t.dir + "/store/names.db", &db) == SQLITE_OK)
        defer { sqlite3_close(db) }
        try #require(sqlite3_exec(db, "DROP INDEX IF EXISTS inode_data", nil, nil, nil) == SQLITE_OK)
        var reopened: OpaquePointer?
        try #require(ns_open(t.dir + "/store", 0, &reopened) == 0)
        defer { ns_close(reopened) }
        var query: OpaquePointer?
        try #require(sqlite3_prepare_v2(db, "SELECT ino FROM inode WHERE data=?1 LIMIT 1", -1, &query, nil) == SQLITE_OK)
        defer { sqlite3_finalize(query) }
        sqlite3_bind_int64(query, 1, 1)
        #expect(sqlite3_step(query) == SQLITE_DONE)
        #expect(sqlite3_stmt_status(query, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0) == 0)
    }

    @Test func aFailedLookupStopsCollection() throws {
        let t = NS()
        let paths = ["one", "two"].map { t.dataPath(t.file(root, $0, "live").1) }
        var db: OpaquePointer?
        try #require(sqlite3_open(t.dir + "/store/names.db", &db) == SQLITE_OK)
        defer { sqlite3_close(db) }
        // Let the initial deletes succeed, then raise integer overflow when the collector steps its data lookup.
        let sql = """
            ALTER TABLE inode RENAME TO saved;
            CREATE VIEW inode AS SELECT ino, nlink, abs(-9223372036854775808) AS data FROM saved;
            CREATE TRIGGER discard INSTEAD OF DELETE ON inode BEGIN SELECT 1; END;
            """
        try #require(sqlite3_exec(db, sql, nil, nil, nil) == SQLITE_OK)
        #expect(ns_gc(t.s) == -5)
        for path in paths { #expect(try String(contentsOfFile: path, encoding: .utf8) == "live") }
    }

    @Test func aCollectionTakesWhatNothingNames() {
        let t = NS()
        let (_, kept) = t.file(root, "kept", "k")
        var id: UInt64 = 0
        var path = [CChar](repeating: 0, count: 1200)
        #expect(ns_data_new(t.s, &id, &path, path.count) == 0)  // made, never named: a dockless stopped half way
        let orphan = str(path)
        FileManager.default.createFile(atPath: orphan, contents: Data("o".utf8))
        #expect(ns_gc(t.s) == 1)
        #expect(access(orphan, F_OK) != 0)
        #expect(access(t.dataPath(kept), F_OK) == 0)
    }

    @Test func aCollectionSetsTheInodeOnItsHostObject() {
        let t = NS()
        let (_, f) = t.file(root, "f", "x")
        let h = t.dataPath(f)
        removexattr(h, "dev.tnayuki.dockless.ino", XATTR_NOFOLLOW)  // (a crash after the row, before the attribute)
        #expect(ns_gc(t.s) == 0)
        var v = [CChar](repeating: 0, count: 24)
        let k = getxattr(h, "dev.tnayuki.dockless.ino", &v, 23, 0, XATTR_NOFOLLOW)
        #expect(k > 0 && str(v) == String(f, radix: 16))
    }

    // another store mounted in this one (a volume): its inodes tagged with its number, its calls its own;
    // across the two EXDEV, a read-only one EROFS
    @Test func aMountedStoreIsItsOwn() {
        let t = NS()
        var m: OpaquePointer?
        #expect(ns_open(t.dir + "/vol", 1, &m) == 0)
        #expect(ns_attach(t.s, 1, m, "/v", 0) == 0)
        let vroot = UInt64(1) << UInt64(NS_TSHIFT) | root
        let (r, f) = t.mkdir(vroot, "Makefile")
        #expect(r == 0 && f >> UInt64(NS_TSHIFT) == 1)
        #expect(t.look(vroot, "Makefile") == (0, f))
        #expect(t.look(root, "Makefile").0 == -2)
        #expect(t.attr(f).1.ino == f)
        let (_, d) = t.mkdir(root, "d")
        #expect(t.rename(vroot, "Makefile", d, "m") == -18)
        #expect(ns_link(t.s, f, d, "m", 1) == -18)
        var p = [CChar](repeating: 0, count: 256)
        #expect(ns_path(t.s, f, &p, p.count) > 0 && str(p) == "/v/Makefile")
        var ro: OpaquePointer?
        #expect(ns_open(t.dir + "/vol", 0, &ro) == 0)
        #expect(ns_attach(t.s, 2, ro, "/r", 1) == 0)
        let rroot = UInt64(2) << UInt64(NS_TSHIFT) | root
        #expect(t.look(rroot, "Makefile").0 == 0)
        #expect(t.mkdir(rroot, "x").0 == -30)
        #expect(ns_chmod(t.s, rroot, 0o700) == -30)
    }

    @Test func twoConnectionsAtOnce() async {
        let a = NS()
        let b = NS(dir: a.dir)  // the same store, its own connection (as another dockless on it)
        let (_, da) = a.mkdir(root, "a")
        let (r, db) = b.mkdir(root, "b")
        #expect(r == 0)
        #expect(a.look(root, "b") == (0, db))  // each sees what the other committed
        await withTaskGroup(of: Void.self) { g in
            g.addTask { for i in 0..<300 { a.file(da, "f\(i)") } }
            g.addTask { for i in 0..<300 { b.file(db, "f\(i)") } }
            g.addTask { for i in 0..<300 { _ = a.rename(da, "f\(i)", da, "F\(i)") } }  // (some not made yet: ENOENT)
        }
        #expect(a.names(da).count == 300)
        #expect(b.names(db).count == 300)
        #expect(a.attr(root).1.nlink == 4)
    }
}
