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
    static func patched(_ config: JSON, layers: Int, layerTime: String?, epoch: Int64? = nil, base: JSON? = nil, steps: [Bool]? = nil) -> JSON {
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
        let c = Self.patched(["history": history], layers: 2, layerTime: "2026-12-17T00:00:00Z", epoch: nil, base: nil, steps: [false, true])
        #expect((c["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, true, false])
        // a base image whose history does not match its layers: the base's items are made to match,
        // the steps' kept (one from before 0.6 with an item for a step that made no layer; one with none)
        let old = [base[0], ["created_by": "RUN true"], ["created_by": "COPY new /"]]
        let fixed = Self.patched(["history": old], layers: 2, layerTime: nil, epoch: nil, base: nil, steps: [true])
        #expect((fixed["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, true, false])
        let bare = Self.patched(["history": [["created_by": "COPY new /"]]], layers: 2, layerTime: "2026-12-17T00:00:00Z", epoch: nil, base: nil, steps: [true])
        let items = bare["history"] as? [JSON] ?? []
        #expect(items.map { $0["created_by"] as? String } == ["created by buildkit", "COPY new /"] && Self.times(bare) == ["2026-12-17T00:00:00Z", "2026-12-17T00:00:00Z"])
        // without steps: as BuildKit's, the last items over the layers are marked
        let plain = Self.patched(["history": history], layers: 2, layerTime: nil)
        #expect((plain["history"] as? [JSON])?.map { $0["empty_layer"] as? Bool ?? false } == [false, false, true])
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
        #expect(try ImageTimes.exporterEpoch([attr], options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == 5)
        #expect(try ImageTimes.exporterEpoch([], options: ["build-arg:SOURCE_DATE_EPOCH": "7"]) == 7)
        #expect(try ImageTimes.exporterEpoch([], options: ["build-arg:SOURCE_DATE_EPOCH": "$(git log)"]) == nil)
        let bad = Bk_Exporter.with { $0.attrs = ["source-date-epoch": "soon"] }
        #expect(throws: Failure.self) { try ImageTimes.exporterEpoch([bad], options: [:]) }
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
