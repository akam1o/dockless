import Foundation
import Testing

@testable import DklCore

@Suite struct BuildKitSyntaxTests {
    init() { _ = TestEnv.home }  // the test store, before anything reads Store.home

    typealias B = Build.Builder

    @Test func paths() {
        #expect(B.cleanPath("a/./b/../c", base: "/w") == "/w/a/c")
        #expect(B.cleanPath("/../x") == "/x")
        #expect(B.cleanPath(".", base: "/") == "/")
    }

    @Test func httpSourceNames() throws {
        let url = try #require(URL(string: "https://example.com/dl/tool-1.2.tar.gz?sig=x"))
        #expect(try B.httpFileName(url, override: nil) == "tool-1.2.tar.gz")
        #expect(try B.httpFileName(url, override: "context") == "context")
        #expect(try B.httpFileName(URL(string: "https://example.com/")!, override: nil) == "download")
        for name in ["", ".", "..", "dir/file", "bad\0name"] {
            #expect(throws: Failure.self) { try B.httpFileName(url, override: name) }
        }
    }

    @Test func ignorePatterns() {
        let ps = ["node_modules", "**/*.log", "*.md", "!README.md", "build/", "!build/keep"].compactMap(B.pattern)
        #expect(B.matches(ps, "node_modules/x/y.js"))
        #expect(B.matches(ps, "a/b/debug.log") && B.matches(ps, "debug.log"))
        #expect(B.matches(ps, "CHANGES.md") && !B.matches(ps, "README.md"))
        #expect(!B.matches(ps, "docs/CHANGES.md"))  // * stops at a slash
        #expect(B.matches(ps, "build/out.o") && !B.matches(ps, "build/keep") && !B.matches(ps, "build/keep/x"))
        #expect(!B.matches(ps, "src/main.go"))
    }

    // the times BuildKit's exporter puts in a Dockerfile build's config (issue #12)
    typealias JSON = [String: Any]
    static func patched(_ config: JSON, layers: Int, layerTime: String?, epoch: Int64? = nil, base: JSON? = nil, steps: [String?]? = nil) -> JSON {
        var c = config
        ImageTimes.patch(&c, layers: layers, layerTime: layerTime, epoch: epoch, base: base, steps: steps)
        return c
    }
    static func times(_ c: JSON) -> [String?] { (c["history"] as? [JSON] ?? []).map { $0["created"] as? String } }

    @Test func scratchCopyGetsTheLayersTime() {
        let t = "2026-12-17T01:02:03.123456789Z"
        let c = Self.patched(["os": "linux", "history": [["created_by": "COPY hello.txt / # buildkit", "comment": "buildkit.dockerfile.v0"]]], layers: 1, layerTime: t)
        #expect(c["created"] as? String == t)
        #expect(Self.times(c) == [t])
        #expect((c["history"] as? [JSON])?.first?["comment"] as? String == "buildkit.dockerfile.v0")
    }

    @Test func newItemsTakeTheFirstNewLayersTime() {
        let base: [JSON] = [["created": "2025-01-01T00:00:00Z", "created_by": "ADD rootfs"], ["created": "2025-01-02T00:00:00Z", "created_by": "CMD", "empty_layer": true]]
        let t = "2026-12-17T00:00:00Z"
        let history = base + [["created_by": "ENV A=1", "empty_layer": true], ["created_by": "RUN make"], ["created_by": "CMD x", "empty_layer": true]]
        let c = Self.patched(["history": history], layers: 2, layerTime: t)
        #expect(Self.times(c) == ["2025-01-01T00:00:00Z", "2025-01-02T00:00:00Z", t, t, t])
        #expect(c["created"] as? String == t)
        // metadata alone after FROM: the base image's last time, as BuildKit's
        let meta = Self.patched(["history": base + [["created_by": "ENV A=1", "empty_layer": true]]], layers: 1, layerTime: t)
        #expect(meta["created"] as? String == "2025-01-02T00:00:00Z")
        // nothing with a time (FROM scratch, LABEL): created null, as Go writes a nil time
        let none = Self.patched(["history": [["created_by": "LABEL a=b", "empty_layer": true]]], layers: 0, layerTime: nil)
        #expect(none["created"] is NSNull && Self.times(none) == [nil])
        // that image clamped to another output's epoch later: its null is no time given, the epoch's
        // the image's time, as when the epoch was the build's own
        let later = Self.patched(none, layers: 0, layerTime: nil, epoch: 1_600_000_000)
        let direct = Self.patched(["history": [["created_by": "LABEL a=b", "empty_layer": true]]], layers: 0, layerTime: nil, epoch: 1_600_000_000)
        #expect(later["created"] as? String == "2020-09-13T12:26:40Z" && Self.times(later) == ["2020-09-13T12:26:40Z"])
        #expect(NSDictionary(dictionary: later).isEqual(to: direct))
        // a given time stays
        #expect(Self.patched(["created": "2020-01-01T00:00:00Z"], layers: 1, layerTime: t)["created"] as? String == "2020-01-01T00:00:00Z")
    }

    @Test func historyMatchesTheLayers() {
        let t = "2026-12-17T00:00:00Z"
        let more = Self.patched(["history": [["created_by": "COPY a /"]]], layers: 3, layerTime: t)
        let items = more["history"] as? [JSON] ?? []
        #expect(items.count == 3 && items[2]["created_by"] as? String == "created by buildkit")
        #expect(items[1]["comment"] as? String == "buildkit.exporter.image.v0" && Self.times(more) == [t, t, t])
        let fewer = Self.patched(["history": [["created_by": "COPY a /"], ["created_by": "COPY b /"]]], layers: 1, layerTime: t)
        #expect((fewer["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, true])
    }

    // a step that changed nothing made no layer: its item has none, not the last one's
    @Test func stepsWithoutLayersHaveNone() {
        let base: [JSON] = [["created": "2025-01-01T00:00:00Z", "created_by": "ADD rootfs"]]
        let history = base + [["created_by": "RUN true"], ["created_by": "COPY file /"]]
        let c = Self.patched(["history": history], layers: 2, layerTime: "2026-12-17T00:00:00Z", epoch: nil, base: nil, steps: [nil, "2026-12-17T00:00:00Z"])
        #expect((c["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, true, false])
        // a base image whose history does not match its layers: the base's items are made to match,
        // the steps' kept (one from before 0.6 with an item for a step that made no layer; one with none)
        let old = [base[0], ["created_by": "RUN true"], ["created_by": "COPY new /"]]
        let fixed = Self.patched(["history": old], layers: 2, layerTime: nil, epoch: nil, base: nil, steps: ["2026-12-17T00:00:00Z"])
        #expect((fixed["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, true, false])
        let bare = Self.patched(["history": [["created_by": "COPY new /"]]], layers: 2, layerTime: "2026-12-17T00:00:00Z", epoch: nil, base: nil, steps: ["2026-12-17T00:00:00Z"])
        let items = bare["history"] as? [JSON] ?? []
        #expect(items.map { $0["created_by"] as? String } == ["created by buildkit", "COPY new /"] && Self.times(bare) == ["2026-12-17T00:00:00Z", "2026-12-17T00:00:00Z"])
        // without steps: as BuildKit's, the last items over the layers are marked
        let plain = Self.patched(["history": history], layers: 2, layerTime: nil)
        #expect((plain["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, false, true])
    }

    // each step's layer has its own time (its cache entry's), not the last layer's
    @Test func stepsKeepTheirOwnTimes() throws {
        let base: [JSON] = [["created": "2025-01-01T00:00:00Z", "created_by": "ADD rootfs"]]
        let history = base + [["created_by": "COPY a /"], ["created_by": "ENV X=1", "empty_layer": true], ["created_by": "COPY b /"]]
        let a = "2026-12-01T00:00:00.000000001Z"
        let b = "2026-12-17T00:00:00.000000002Z"
        let c = Self.patched(["history": history], layers: 3, layerTime: b, steps: [a, b])
        // (the metadata item between: the next new time, as BuildKit fills one)
        #expect(Self.times(c) == ["2025-01-01T00:00:00Z", a, b, b] && c["created"] as? String == b)
        // the solver's record beside the image: a line a step, "-" for none
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: dir) }
        #expect(ImageTimes.readSteps(dir.path) == nil)
        ImageTimes.writeSteps([a, nil, b], to: dir.path)
        #expect(ImageTimes.readSteps(dir.path) == [a, nil, b])
        // Go's times: nanoseconds always written; its zero time is none
        #expect(ImageTimes.format(timespec(tv_sec: 1_797_469_323, tv_nsec: 5)) == "2026-12-17T01:02:03.000000005Z")
        #expect(ImageTimes.given("0001-01-01T00:00:00Z") == nil && ImageTimes.given(a) == a && ImageTimes.given(nil) == nil)
    }

    // a raw LLB result's config: BuildKit's default one, each layer described as BuildKit does
    @Test func rawLLBConfig() throws {
        var st = Build.Stage()
        st.diffs = ["sha256:a", "sha256:b", "sha256:c"]
        st.baseLayers = [(created: "2025-01-01T00:00:00Z", by: "pulled from alpine")]
        st.steps = ["2026-12-01T00:00:00Z", nil, "2026-12-17T00:00:00Z"]
        st.notes = ["mount / from exec /bin/sh -c make", nil, nil]
        let config = try #require(JSONSerialization.jsonObject(with: ImageTimes.rawConfig(st, epoch: nil)) as? JSON)
        let items = config["history"] as? [JSON] ?? []
        #expect(items.map { $0["created_by"] as? String } == ["pulled from alpine", "mount / from exec /bin/sh -c make", "created by buildkit"])
        #expect(Self.times(config) == ["2025-01-01T00:00:00Z", "2026-12-01T00:00:00Z", "2026-12-17T00:00:00Z"])
        #expect(items.allSatisfy { $0["comment"] as? String == "buildkit.exporter.image.v0" } && config["created"] as? String == "2026-12-17T00:00:00Z")
        let inner = config["config"] as? JSON
        #expect(inner?["WorkingDir"] as? String == "/" && (inner?["Env"] as? [String])?.first?.hasPrefix("PATH=") == true)
        let clamped = try #require(JSONSerialization.jsonObject(with: ImageTimes.rawConfig(st, epoch: 1_700_000_000)) as? JSON)
        #expect(Self.times(clamped) == ["2023-11-14T22:13:20Z", "2023-11-14T22:13:20Z", "2023-11-14T22:13:20Z"])
    }

    // rewrite-timestamp: a layer's entries later than the epoch get it, its other bytes stay
    @Test func rewriteTimestampClampsALayer() throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: dir) }
        for (name, time) in [("old", 1000), ("new", 2_000_000_000)] {
            let f = dir.appendingPathComponent(name)
            try Data(name.utf8).write(to: f)
            try FileManager.default.setAttributes([.modificationDate: Date(timeIntervalSince1970: TimeInterval(time))], ofItemAtPath: f.path)
        }
        let tar = dir.appendingPathComponent("layer.tar").path
        let out = dir.appendingPathComponent("clamped.tar").path
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
        p.arguments = ["--format", "ustar", "-cf", tar, "-C", dir.path, "old", "new"]
        try p.run()
        p.waitUntilExit()
        try RewriteTimestamp.clamp(tar, to: out, epoch: 1_500_000_000)
        let data = [UInt8](try Data(contentsOf: URL(fileURLWithPath: out)))
        #expect(data.count == (try Data(contentsOf: URL(fileURLWithPath: tar))).count)
        var times: [String: Int64] = [:]
        var at = 0
        while at + 512 <= data.count, data[at] != 0 {
            let header = Array(data[at..<(at + 512)])
            let name = String(decoding: header[0..<100].prefix { $0 != 0 }, as: UTF8.self)
            times[name] = try RewriteTimestamp.number(header[136..<148])
            var check = header
            check.replaceSubrange(148..<156, with: [UInt8](repeating: 0x20, count: 8))
            #expect(Int(try RewriteTimestamp.number(header[148..<156])) == check.reduce(0) { $0 + Int($1) }, "\(name)")
            at += 512 + (Int(try RewriteTimestamp.number(header[124..<136])) + 511) / 512 * 512
        }
        #expect(times == ["old": 1000, "new": 1_500_000_000])
        // PAX records: the times clamped, their lengths counted anew, the others as they were
        let records = Data("30 mtime=1999999999.123456789\n13 path=abcd\n16 atime=2.5000\n9 size=7\n".utf8)
        let (pax, size) = RewriteTimestamp.pax(records, epoch: 5)
        #expect(String(decoding: pax, as: UTF8.self) == "11 mtime=5\n13 path=abcd\n16 atime=2.5000\n9 size=7\n" && size == 7)
        // a binary value (an extended attribute's) kept byte for byte
        let xattr = Data("26 SCHILY.xattr.user.a=".utf8) + Data([0xff, 0x00]) + Data("\n".utf8) + Data("20 ctime=1999999999\n".utf8)
        #expect(RewriteTimestamp.pax(xattr, epoch: 5).0 == xattr.prefix(26) + Data("11 ctime=5\n".utf8))
        // an entry whose size a PAX header gives (its ustar field 0, as dockless writes a large file's):
        // its contents copied as contents, the entry after it found
        func entry(_ name: String, _ type: Character, size: Int, mtime: Int64) -> [UInt8] {
            var h = [UInt8](repeating: 0, count: 512)
            h.replaceSubrange(0..<name.utf8.count, with: Array(name.utf8))
            RewriteTimestamp.put(&h, 100, 8, 0o644)
            RewriteTimestamp.put(&h, 124, 12, Int64(size))
            RewriteTimestamp.put(&h, 136, 12, mtime)
            h[156] = type.asciiValue!
            h.replaceSubrange(257..<265, with: Array("ustar\u{0}00".utf8))
            RewriteTimestamp.checksum(&h)
            return h
        }
        func padded(_ b: [UInt8]) -> [UInt8] { b + [UInt8](repeating: 0, count: (512 - b.count % 512) % 512) }
        let record = Array("12 size=600\n".utf8)
        let contents = [UInt8](repeating: 0x41, count: 600)
        var big = entry("PaxHeader", "x", size: record.count, mtime: 0) + padded(record)
        big += entry("big", "0", size: 0, mtime: 2_000_000_000) + padded(contents)
        big += entry("after", "0", size: 1, mtime: 2_000_000_000) + padded([0x42]) + [UInt8](repeating: 0, count: 1024)
        let bigTar = dir.appendingPathComponent("big.tar").path
        let bigOut = dir.appendingPathComponent("big-clamped.tar").path
        try Data(big).write(to: URL(fileURLWithPath: bigTar))
        try RewriteTimestamp.clamp(bigTar, to: bigOut, epoch: 1_500_000_000)
        let clamped = [UInt8](try Data(contentsOf: URL(fileURLWithPath: bigOut)))
        #expect(clamped.count == big.count && Array(clamped[1536..<2136]) == contents)
        let afterTime = try RewriteTimestamp.number(clamped[(2560 + 136)..<(2560 + 148)])
        #expect(String(decoding: clamped[2560..<2565], as: UTF8.self) == "after" && afterTime == 1_500_000_000)
        // number fields: space padding on either side; a time before 1970 written as 1970
        #expect(try RewriteTimestamp.number(ArraySlice(Array("   00000123 ".utf8))) == 0o123)
        var header = [UInt8](repeating: 0, count: 512)
        RewriteTimestamp.put(&header, 136, 12, -1)
        #expect(try RewriteTimestamp.number(header[136..<148]) == 0)
    }

    // fsutil's FollowPaths: a link on the way is kept, and what it names followed
    @Test func followPathsThroughLinks() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: root.appendingPathComponent("real"), withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createSymbolicLink(atPath: root.appendingPathComponent("link").path, withDestinationPath: "real")
        try Data("x".utf8).write(to: root.appendingPathComponent("real/f.txt"))
        #expect(B.followPaths(root.path, ["link/f.txt"]) == [["link"], ["real", "f.txt"]])
        #expect(B.followPaths(root.path, ["real/*.txt", "/other"]) == [["other"], ["real", "*.txt"]])
        #expect(B.followPaths(root.path, ["."]) == [[]])
        // a target's ".." after a link in it: walked in order, past where that link leads
        let fm = FileManager.default
        try fm.createDirectory(at: root.appendingPathComponent("dir/sub"), withIntermediateDirectories: true)
        try fm.createSymbolicLink(atPath: root.appendingPathComponent("pivot").path, withDestinationPath: "dir/sub")
        try fm.createSymbolicLink(atPath: root.appendingPathComponent("alias").path, withDestinationPath: "pivot/../f")
        #expect(B.followPaths(root.path, ["alias"]) == [["alias"], ["dir", "f"], ["pivot"]])
        // under a wildcard match: what follows walked under each match, its links followed
        try fm.createDirectory(at: root.appendingPathComponent("src1"), withIntermediateDirectories: true)
        try fm.createSymbolicLink(atPath: root.appendingPathComponent("src1/alias.txt").path, withDestinationPath: "../test.txt")
        #expect(B.followPaths(root.path, ["src*/alias.txt"]) == [["src*", "alias.txt"], ["src1", "alias.txt"], ["test.txt"]])
        // matches without links add nothing the pattern does not cover; a ".." after one does
        for i in 0..<50 { try fm.createDirectory(at: root.appendingPathComponent("pkgs/p\(i)"), withIntermediateDirectories: true) }
        #expect(B.followPaths(root.path, ["pkgs/*/package.json"]) == [["pkgs", "*", "package.json"]])
        #expect(B.followPaths(root.path, ["pkgs/p1*/../x"]).contains(["pkgs", "x"]))
        // names that are wildcards themselves: matched names, not patterns again (no walk without end),
        // and a link's target to such a name kept escaped
        var nest = root.appendingPathComponent("wild")
        for _ in 0..<8 {
            for name in ["*", "?"] { try fm.createDirectory(at: nest.appendingPathComponent(name), withIntermediateDirectories: true) }
            nest = nest.appendingPathComponent("*")
        }
        let started = Date()
        let wild = B.followPaths(root.path, ["wild/*/*/*/*/*/*/f"])
        #expect(Date().timeIntervalSince(started) < 5)
        #expect(wild == [["wild", "*", "*", "*", "*", "*", "*", "f"]])
        try fm.createDirectory(at: root.appendingPathComponent("lnk/?"), withIntermediateDirectories: true)
        try fm.createDirectory(at: root.appendingPathComponent("lnk/*"), withIntermediateDirectories: true)
        try fm.createSymbolicLink(atPath: root.appendingPathComponent("lnk/?/to").path, withDestinationPath: "../*")
        #expect(B.followPaths(root.path, ["lnk/?/to/x"]) == [["lnk", "?", "to", "x"], ["lnk", "\\*", "x"], ["lnk", "\\?", "to"]])
        // (an escaped name selects itself alone)
        #expect(B.selects(["lnk", "\\*", "x"], ["lnk", "*", "x"]).all && !B.selects(["lnk", "\\*", "x"], ["lnk", "y", "x"]).all)
        // include patterns: "**" any number of components, a directory kept if a match may be under it
        let txt = ["**", "*.txt"]
        #expect(B.selects(txt, ["root.txt"]).all && B.selects(txt, ["a", "b", "grandchild.txt"]).all)
        #expect(!B.selects(txt, ["a"]).all && B.selects(txt, ["a"]).onTheWay && !B.selects(txt, ["a.go"]).all)
        #expect(B.selects(["src"], ["src", "x", "y"]).all && B.selects(["src", "*.c"], ["src"]) == (false, true))
        #expect(B.selects(["src", "*.c"], ["lib"]) == (false, false))
    }

    @Test func sourceDateEpochClampsNewTimes() throws {
        let baseHistory: [JSON] = [["created": "2030-01-01T00:00:00Z", "created_by": "ADD rootfs"]]
        let history = baseHistory + [["created_by": "RUN a"], ["created_by": "RUN b", "created": "2000-01-01T00:00:00Z"]]
        let c = Self.patched(["history": history], layers: 3, layerTime: "2026-12-17T00:00:00Z", epoch: 1_700_000_000, base: ["history": baseHistory])
        // the base image's time stays even past the epoch; a new one later than it is clamped, an earlier one kept
        #expect(Self.times(c) == ["2030-01-01T00:00:00Z", "2023-11-14T22:13:20Z", "2000-01-01T00:00:00Z"])
        #expect(c["created"] as? String == "2000-01-01T00:00:00Z")
        // without the base config every item is the build's own
        #expect(Self.times(Self.patched(["history": history], layers: 3, layerTime: nil, epoch: 1_700_000_000)).first == "2023-11-14T22:13:20Z")
        #expect(Self.patched(["created": "2026-12-17T00:00:00.5Z"], layers: 0, layerTime: nil, epoch: 1_700_000_000)["created"] as? String == "2023-11-14T22:13:20Z")
        // the exporters' epoch: an output's source-date-epoch, else a numeric build argument
        let attr = Bk_Exporter.with {
            $0.kind = "image"
            $0.attrs = ["source-date-epoch": "5"]
        }
        let plain = Bk_Exporter.with { $0.kind = "image" }
        #expect(try ImageTimes.exporterEpoch(attr, options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == 5)
        #expect(try ImageTimes.exporterEpoch(plain, options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == 7)
        #expect(try ImageTimes.exporterEpoch(plain, options: ["build-arg:SOURCE_DATE_EPOCH": "$(git log)"]) == nil)
        // an empty one given: none, not the frontend's
        let reset = Bk_Exporter.with {
            $0.kind = "image"
            $0.attrs = ["source-date-epoch": ""]
        }
        #expect(try ImageTimes.exporterEpoch(reset, options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == .some(nil))
        // the solve's: the one every image output gets; outputs asking for different ones: none (each its own at export)
        #expect(try ImageTimes.sharedEpoch([attr, attr], options: [:]) == (5, false))
        #expect(try ImageTimes.sharedEpoch([attr, plain], options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == (.some(nil), true))
        #expect(try ImageTimes.sharedEpoch([reset, plain], options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == (.some(nil), true))
        #expect(try ImageTimes.sharedEpoch([], options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == (7, false))
        // boolean options as Go reads them
        #expect(try ImageTimes.bool("TRUE", key: "k") && ImageTimes.bool("1", key: "k") && !ImageTimes.bool("f", key: "k") && !ImageTimes.bool(nil, key: "k"))
        #expect(throws: Failure.self) { try ImageTimes.bool("yes", key: "k") }
        // a restored chain's layer times go to the steps that made layers, from the top down
        #expect(ImageTimes.realign(["a", nil, "b", "c"], layerTimes: ["x", nil, "z"]) == ["x", nil, "b", "z"])
        #expect(ImageTimes.realign(["a", "b"], layerTimes: ["w", "x", "y", "z"]) == ["y", "z"])
        let bad = Bk_Exporter.with { $0.attrs = ["source-date-epoch": "soon"] }
        #expect(throws: Failure.self) { try ImageTimes.exporterEpoch(bad, options: [:]) }
    }

    @Test func rfc3339Times() {
        #expect(API.date("2026-12-17T01:02:03Z")?.timeIntervalSince1970 == 1_797_469_323)
        #expect(API.date("2026-12-17T10:02:03+09:00")?.timeIntervalSince1970 == 1_797_469_323)
        let frac = API.date("2026-12-17T01:02:03.250000000Z")?.timeIntervalSince1970 ?? 0
        #expect(abs(frac - 1_797_469_323.25) < 1e-6)
        #expect(API.date("") == nil && API.date("yesterday") == nil)
        #expect(API.time("2026-12-17T01:02:03.999999999Z")?.seconds == 1_797_469_323)  // (not carried into the next second)
        #expect(API.time("2026-12-17T01:02:03.999999999Z")! < API.time("2026-12-17T01:02:04Z")!)
        #expect(API.time("2026-12-17T01:02:03.5Z")?.nanos == 500_000_000)
    }

}
