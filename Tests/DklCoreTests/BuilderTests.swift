// dockless build end to end on the stand-in engine (TestSupport.swift): RUN steps run on the Mac in the
// step's temporary directory, so the Dockerfiles here keep to relative paths in what they run.
import CryptoKit
import Darwin
import DocklessKit
import Foundation
import Testing

@testable import DklCore

@Suite(.serialized) struct BuilderTests {
    init() { TestEnv.image("unit/build-base:1", files: ["base.txt": "base\n"], config: ["Env": ["PATH=/usr/bin:/bin"], "WorkingDir": "/", "Labels": ["base": "1"]]) }

    // a context directory with these files; a Dockerfile among them
    func context(_ files: [String: String]) -> String {
        let d = TestEnv.dir("ctx")
        for (rel, text) in files {
            Store.mkdirs(("\(d)/\(rel)" as NSString).deletingLastPathComponent)
            try! text.write(toFile: "\(d)/\(rel)", atomically: true, encoding: .utf8)
        }
        return d
    }
    func build(_ args: [String]) throws -> Int32 {
        _ = TestEnv.home
        let b = Build.Builder()
        b.spawn = TestEnv.buildStep
        return try b.main(args)
    }

    // A host directory as a reference first layer, independent of the builder.
    func fixtureLayer(_ root: String) throws -> String {
        try Store.withLayersLock(exclusive: false) {
            let layer = try Layers.commit(parent: nil, upper: root, chains: Store.home + "/chains")
            Store.pin("build", [layer.chain], layers: [layer.diff])
            return layer.diff
        }
    }
    // an image's tree (written out to look at; none for an image without layers) and config
    func image(_ tag: String) -> (root: String, config: [String: Any]) {
        let dir = Store.imageDir(tag) ?? "/nonexistent"
        let cfg = API.load("\(dir)/config.json")?["config"] as? [String: Any] ?? [:]
        if let lower = Store.lower(ofImage: dir) {
            let out = TestEnv.dir("image") + "/root"
            Layers.export(lower: lower, upper: nil, "/", to: out)
            return (out, cfg)
        }
        return (TestEnv.dir("image"), cfg)
    }
    func read(_ p: String) -> String? { try? String(contentsOfFile: p, encoding: .utf8) }

    @Test func scratchCache() throws {
        let b = Build.Builder()
        b.dir = TestEnv.dir("scratch")
        b.sdir = b.dir
        b.stages = [try b.fromStage("scratch", name: "base")]
        var old = "scratch"
        Build.Builder.keyNext(&old, "")
        #expect(b.stages[0].key != old)
        var st = try b.fromStage("base", name: nil)
        let src = try b.sourceRoot("base")
        #expect(src.lower == nil)
        #expect(try FileManager.default.contentsOfDirectory(atPath: src.root).isEmpty)
        #expect(Layers.isStore(st.root) && Layers.isStore(b.stages[0].root))
        st.key = UUID().uuidString
        defer { Store.unpin("build") }
        try Build.Builder.cacheStore(&st)
        #expect(read(Build.Builder.cachePath(st.key)) == "-\n")
        var hash = SHA256()
        try b.copy(st, ["--from=base", "/", "/out"], add: false, dry: false, &hash)
        #expect(try Build.Builder.stageStore(st).mode("/out") & 0o777 == 0o755)
        let hit = try Build.Builder.cacheHit(&st)
        try #require(hit)
        #expect(st.chain == nil && st.diffs.isEmpty)
        #expect(try Build.Builder.stageStore(st).isEmpty)
        #expect(st.lower == (try Store.effectiveLower(nil)))
    }

    @Test func ownerRanges() throws {
        let b = Build.Builder()
        b.ctx = context(["f": "payload"])
        b.sdir = TestEnv.dir("owners")
        let st = try b.fromStage("scratch", name: nil)
        var hash = SHA256()
        for spec in ["-1:0", "0:-1", "4294967296", "0:4294967296", "99999999999999999999"] {
            #expect(throws: Failure.self) { try b.copy(st, ["--chown=\(spec)", "f", "/f"], add: false, dry: false, &hash) }
        }
        #expect(try b.ownerIDs("4294967295:0", st)?.uid == Int(UInt32.max))
        var mount = try Build.Builder.parseMount("type=cache,target=/x", workdir: "/")
        mount.gid = Int(UInt32.max) + 1
        #expect(throws: Failure.self) { try b.makeCache(mount, at: b.sdir + "/cache") }
        for key in ["uid", "gid"] {
            #expect(throws: Failure.self) { try Build.Builder.parseMount("type=cache,target=/x,\(key)=4294967296", workdir: "/") }
        }
    }

    @Test func workdirHostPathLimit() throws {
        let b = Build.Builder()
        b.sdir = TestEnv.dir("workdir")
        let st = try b.fromStage("scratch", name: nil)
        let prefix = String(repeating: "/" + String(repeating: "a", count: 99), count: 8)
        let path = prefix + "/" + String(repeating: "b", count: Int(PATH_MAX) - st.root.utf8.count - prefix.utf8.count - 2)
        #expect(Layers.up(lower: st.lower, upper: st.root, path, mkdirs: true) == st.root + path)
        #expect(Layers.up(lower: st.lower, upper: st.root, path + "b", mkdirs: true) == nil)
    }

    @Test func deepStoreWalks() throws {
        let b = Build.Builder()
        b.sdir = TestEnv.dir("deep")
        let stage = try b.fromStage("scratch", name: nil)
        let root = stage.root
        let lower = stage.lower
        let path = "/tree" + String(repeating: "/d", count: 200)
        try #require(Layers.up(lower: lower, upper: root, path, mkdirs: true) != nil)
        let dst = TestEnv.dir("export") + "/root"
        let done = DispatchSemaphore(value: 0)
        defer { Store.unpin("build") }
        Thread.detachNewThread {
            defer { done.signal() }
            let fd = open("/dev/null", O_WRONLY)
            defer { close(fd) }
            #expect(Layers.tar(lower: lower, upper: root, "/tree", top: "tree", to: fd))
            #expect(Layers.export(lower: lower, upper: root, "/", to: dst))
            #expect(Store.isDir(dst + path))
            do {
                try Store.withLayersLock(exclusive: false) {
                    let chains = Store.home + "/chains"
                    let layer = try Layers.commit(parent: nil, upper: root, chains: chains)
                    Store.pin("build", [layer.chain], layers: [layer.diff])
                    let chain = chains + "/" + layer.chain
                    #expect(Layers.has(lower: chain, path))
                    #expect(Layers.tar(lower: chain, upper: nil, "/tree", top: "tree", to: fd))
                    let copy = TestEnv.dir("copy")
                    try #require(Layers.createStore(copy, dev: false))
                    #expect(Layers.up(lower: chain, upper: copy, "/tree", all: true) != nil)
                    #expect(try Layers.Stage(lower: lower, upper: copy).mode(path) & UInt32(S_IFMT) == UInt32(S_IFDIR))
                }
            } catch { Issue.record(error) }
        }
        done.wait()
    }

    @Test func scratchFirstLayer() throws {
        let b = Build.Builder()
        b.ctx = context(["tool": "payload"])
        b.sdir = TestEnv.dir("scratch")
        var st = try b.fromStage("scratch", name: nil)
        let plain = context(["tool": "payload"])
        try #require(chmod(plain + "/tool", 0o755) == 0)
        try #require(setxattr(plain + "/tool", "dev.tnayuki.dockless.owner", "42:43", 5, 0, XATTR_NOFOLLOW) == 0)
        var hash = SHA256()
        let args = ["--chmod=755", "--chown=42:43", "tool", "/tool"]
        try b.copy(st, args, add: false, dry: false, &hash)
        // COPY timestamps a new file at creation. Compare the two tar streams at the same second.
        let file = try #require(Layers.stat(lower: st.lower, upper: st.root, "/tool"))
        var times = Array(repeating: timeval(tv_sec: Int(file.mtime), tv_usec: 0), count: 2)
        try #require(utimes(plain + "/tool", &times) == 0)
        defer { Store.unpin("build") }
        let diff = try fixtureLayer(plain)
        try Build.Builder.commit(&st)
        #expect(st.diffs == ["sha256:" + diff])
        #expect(st.lower == st.chain)
        #expect(st.diffs == ["sha256:" + (st.chain! as NSString).lastPathComponent])
    }

    @Test func scratchCopyFrom() throws {
        let b = Build.Builder()
        b.dir = TestEnv.dir("copy")
        b.sdir = b.dir
        var src = try b.fromStage("scratch", name: "src")
        let input = TestEnv.dir("input")
        Store.mkdirs(input + "/files")
        let file = input + "/files/x"
        try "same".write(toFile: file, atomically: false, encoding: .utf8)
        try #require(link(file, input + "/files/y") == 0)
        var old = Array(repeating: timeval(tv_sec: 123, tv_usec: 0), count: 2)
        try #require(utimes(file, &old) == 0)
        defer { Store.unpin("build") }
        let source = try fixtureLayer(input)
        src.chain = Store.home + "/chains/" + source
        src.diffs = ["sha256:" + source]
        try Build.Builder.resetRoot(&src)
        b.stages = [src]
        let plain = context(["out/x": "same", "out/y": "same"])
        var st = try b.fromStage("scratch", name: nil)
        var hash = SHA256()
        let args = ["--from=src", "/files", "/out"]
        try b.copy(st, args, add: false, dry: false, &hash)
        let lower = st.lower
        for name in ["/out/x", "/out/y", "/out"] {
            let entry = try #require(Layers.stat(lower: lower, upper: st.root, name))
            #expect(entry.mtime > 123)
            var times = Array(repeating: timeval(tv_sec: Int(entry.mtime), tv_usec: 0), count: 2)
            try #require(utimes(plain + name, &times) == 0)
        }
        let diff = try fixtureLayer(plain)
        try Build.Builder.commit(&st)
        #expect(st.diffs == ["sha256:" + diff])
    }

    @Test func copyFromDirectoryModes() throws {
        let b = Build.Builder()
        b.dir = TestEnv.dir("copy")
        b.sdir = b.dir
        defer { Store.unpin("build") }
        let src = try b.fromStage("scratch", name: "src")
        let store = try Build.Builder.stageStore(src)
        try #require(store.mkdir("/private", mode: 0o700) == 0)
        try #require(store.mkdir("/private/sub", mode: 0o710) == 0)
        b.stages = [src]
        let st = try b.fromStage("scratch", name: nil)
        _ = try Build.Builder.layerDir(st, "/app/sub")
        var hash = SHA256()
        for dest in ["/app", "/new"] {
            try b.copy(st, ["--from=src", "/private", dest], add: false, dry: false, &hash)
        }
        let dst = try Build.Builder.stageStore(st)
        #expect(dst.mode("/app") & 0o777 == 0o755)
        #expect(dst.mode("/app/sub") & 0o777 == 0o755)
        #expect(dst.mode("/new") & 0o777 == 0o700)
        #expect(dst.mode("/new/sub") & 0o777 == 0o710)
    }

    @Test func scratchArchive() throws {
        let b = Build.Builder()
        b.ctx = context(["file": "payload"])
        b.sdir = TestEnv.dir("scratch")
        let args = ["--no-mac-metadata", "--no-xattrs", "--uid", "123", "--gid", "456", "-cf", b.ctx + "/files.tar", "-C", b.ctx, "file"]
        try #require(Store.run("/usr/bin/tar", args) == 0)
        defer { Store.unpin("build") }
        let plain = TestEnv.dir("archive")
        try #require(Store.run("/usr/bin/tar", ["-xf", b.ctx + "/files.tar", "-C", plain, "--no-same-owner"]) == 0)
        let diff = try fixtureLayer(plain)
        var st = try b.fromStage("scratch", name: nil)
        var hash = SHA256()
        try b.copy(st, ["files.tar", "/"], add: true, dry: false, &hash)
        try Build.Builder.commit(&st)
        #expect(st.diffs == ["sha256:" + diff])
    }

    func entry(_ type: Character, _ body: String, name: String = "hole", suffix: [UInt8] = []) -> Data {
        var h = Data(count: 512)
        func put(_ s: String, _ at: Int) { h.replaceSubrange(at..<(at + s.utf8.count), with: s.utf8) }
        put(name, 0)
        h.replaceSubrange(name.utf8.count..<(name.utf8.count + suffix.count), with: suffix)
        put(String(format: "%011o", body.utf8.count), 124)
        put("        ", 148)
        h[156] = type.asciiValue!
        put(type == "S" ? "ustar  " : "ustar", 257)
        if type == "S" { put("00000010000", 483) }
        if type == "3" || type == "4" {
            put("0000640", 100)
            put("0000123", 108)
            put("0000456", 116)
            put(type == "3" ? "0000001" : "0000456", 329)
            put(type == "3" ? "0000003" : "0123456", 337)
        }
        put(String(format: "%06o", h.reduce(0) { $0 + Int($1) }), 148)
        h[154] = 0
        return h + Data(body.utf8) + Data(count: (512 - body.utf8.count) % 512)
    }

    func copyBuilder(_ entries: Data) throws -> (Build.Builder, String) {
        let b = Build.Builder()
        b.dir = TestEnv.dir("copy")
        b.sdir = b.dir
        var src = try b.fromStage("scratch", name: "src")
        let tar = entries + Data(count: 1024)
        let diff = Store.hex(SHA256.hash(data: tar))
        let blob = b.dir + "/source.tar"
        try tar.write(to: URL(fileURLWithPath: blob))
        Store.mkdirs(b.dir + "/chains")
        let chain = b.dir + "/chains/" + diff
        try Layers.importLayer(parent: nil, blob: blob, diffID: diff, out: chain)
        src.chain = chain
        src.diffs = ["sha256:" + diff]
        try Build.Builder.resetRoot(&src)
        b.stages = [src]
        return (b, diff)
    }

    @Test func addDevices() throws {
        let b = Build.Builder()
        b.ctx = TestEnv.dir("devices")
        b.sdir = TestEnv.dir("scratch")
        defer { Store.unpin("build") }
        var st = try b.fromStage("scratch", name: nil)
        let tar = entry("3", "", name: "null") + entry("4", "", name: "disk") + Data(count: 1024)
        try tar.write(to: URL(fileURLWithPath: b.ctx + "/devices.tar"))
        for dir in ["/first", "/later"] {
            var hash = SHA256()
            try b.copy(st, ["devices.tar", dir + "/"], add: true, dry: false, &hash)
            try Build.Builder.commit(&st)
            let chain = try #require(st.chain)
            for (name, offset) in [("null", 0), ("disk", 512)] {
                let path = b.ctx + "/out.tar"
                let fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0o600)
                try #require(fd >= 0)
                let ok = Layers.tar(lower: chain, upper: nil, dir + "/" + name, top: name, to: fd)
                close(fd)
                try #require(ok)
                let header = try Data(contentsOf: URL(fileURLWithPath: path))
                try #require(header.count >= 512)
                #expect(header[156] == tar[offset + 156])
                #expect(header[100..<108] == tar[(offset + 100)..<(offset + 108)])
                #expect(header[329..<345] == tar[(offset + 329)..<(offset + 345)])
                let owner = dir == "/first" ? Data("0000000\0".utf8) + Data("0000000\0".utf8) : tar[108..<124]
                #expect(header[108..<124] == owner)
            }
        }
    }

    @Test func layeredDeviceCache() throws {
        let b = Build.Builder()
        b.ctx = context(["Dockerfile": "FROM unit/build-base:1\nADD devices.tar /dev/\n"])
        b.sdir = TestEnv.dir("cache")
        let tar = entry("3", "", name: "null") + Data(count: 1024)
        try tar.write(to: URL(fileURLWithPath: b.ctx + "/devices.tar"))
        let base = try b.fromStage("unit/build-base:1", name: nil)
        try #require(base.chain != nil)
        var hash = SHA256()
        try b.copy(base, ["devices.tar", "/dev/"], add: true, dry: true, &hash)
        let dir = try #require(Store.imageDir("unit/build-base:1"))
        var old = (dir as NSString).lastPathComponent
        Build.Builder.keyNext(&old, "ADD devices.tar /dev/|\(Store.hex(hash.finalize()))")
        var stale = base  // the old snapshot has no device
        stale.key = old
        try Build.Builder.cacheStore(&stale)
        defer { unlink(Build.Builder.cachePath(old)) }
        for _ in 0..<2 {
            #expect(try build(["-t", "unit/devices:1", b.ctx]) == 0)
            let image = try #require(Store.imageDir("unit/devices:1"))
            let chain = try #require(Store.lower(ofImage: image))
            _ = try Layers.copySource(chain, "/dev/null", firstLayer: false, dry: false)
        }
    }

    @Test func copyDeviceMatches() throws {
        let tar = entry("0", "payload", name: "dev/file") + entry("3", "", name: "dev/null") + entry("4", "", name: "dev/disk")
        for base in ["scratch", "unit/build-base:1"] {
            let (b, _) = try copyBuilder(tar)
            let st = try b.fromStage(base, name: nil)
            let lower = try Store.effectiveLower(st.chain)
            var options = [["--exclude=null", "--exclude=disk"]]
            if st.chain != nil { options += [["--exclude=null"], [], ["--parents"]] }
            for (i, flags) in options.enumerated() {
                for dry in [true, false] {
                    var hash = SHA256()
                    try b.copy(st, ["--from=src"] + flags + ["/dev/*", "/out\(i)/"], add: false, dry: dry, &hash)
                    try b.copy(st, ["--from=src", "--exclude=null", "/dev/null", "/out\(i)/"], add: false, dry: dry, &hash)
                }
                let out = "/out\(i)" + (flags.contains("--parents") ? "/dev" : "")
                #expect(Layers.read(lower: lower, upper: st.root, out + "/file") == "payload")
                for name in ["null", "disk"] { #expect(Layers.stat(lower: lower, upper: st.root, out + "/" + name) == nil) }
            }
        }
    }

    @Test func scratchCopyExcludedPipe() throws {
        let (b, _) = try copyBuilder(entry("0", "payload", name: "tree/file") + entry("6", "", name: "tree/pipe"))
        let st = try b.fromStage("scratch", name: nil)
        for dry in [true, false] {
            for path in ["/tree/*", "/tree/pipe"] {
                var hash = SHA256()
                try b.copy(st, ["--from=src", "--exclude=pipe", path, "/out/"], add: false, dry: dry, &hash)
            }
        }
        let lower = try Store.effectiveLower(st.chain)
        #expect(Layers.read(lower: lower, upper: st.root, "/out/file") == "payload")
        #expect(Layers.stat(lower: lower, upper: st.root, "/out/pipe") == nil)
    }

    @Test func scratchCopyWildcard() throws {
        let tar = entry("0", "bad", name: "files/", suffix: [0xff]) + entry("0", "valid", name: "files/\u{fffd}")
        let (b, _) = try copyBuilder(tar)
        let st = try b.fromStage("scratch", name: nil)
        for dry in [true, false] {
            var hash = SHA256()
            do {
                try b.copy(st, ["--from=src", "/files/*", "/out/"], add: false, dry: dry, &hash)
                Issue.record("matched an invalid UTF-8 filename")
            } catch {
                #expect(String(describing: error).contains("invalid UTF-8 filename in /files"))
            }
            try b.copy(st, ["--from=src", "/files/\u{fffd}*", "/out/"], add: false, dry: dry, &hash)
        }
        #expect(Layers.read(lower: try Store.effectiveLower(st.chain), upper: st.root, "/out/\u{fffd}") == "valid")
    }

    @Test func scratchCopySources() throws {
        var tar = entry("0", "payload", name: "tree/file")
        for type: Character in ["3", "4", "6"] { tar += entry(type, "", name: "tree/\(type)") }
        let (b, diff) = try copyBuilder(tar)
        let st = try b.fromStage("scratch", name: nil)
        let lower = try Store.effectiveLower(st.chain)
        func copy(_ path: String, _ options: [String] = [], dry: Bool) throws {
            var hash = SHA256()
            try b.copy(st, ["--from=src"] + options + [path, options == ["--exclude=other"] ? "/filtered" : "/out"], add: false, dry: dry, &hash)
        }
        for options in [[], ["--parents"], ["--exclude=other"]] {
            for dry in [true, false] {
                for type in ["3", "4", "6"] {
                    let path = "/tree/" + type
                    do {
                        try copy(path, options, dry: dry)
                        Issue.record("copied unsupported source \(path)")
                    } catch {
                        #expect(String(describing: error).contains("\(path): unsupported file type"))
                    }
                }
                try copy("/tree", options, dry: dry)
            }
            let out = options.isEmpty ? "/out" : (options == ["--parents"] ? "/out/tree" : "/filtered")
            #expect(Layers.read(lower: lower, upper: st.root, out + "/file") == "payload")
            for type in ["3", "4", "6"] {
                #expect(Layers.stat(lower: lower, upper: st.root, out + "/" + type) == nil)
            }
        }

        // The layer becomes short between hashing the tree and writing its archive.
        try copy("/tree", dry: true)
        try #require(truncate(b.dir + "/layers/" + diff, 16 * 1024 + 3) == 0)
        #expect(throws: Failure.self) { try copy("/tree", dry: false) }
        #expect(Layers.read(lower: lower, upper: st.root, "/out/file") == "payload")
    }

    @Test func shortLayerFailsItsArchive() throws {
        let (b, diff) = try copyBuilder(entry("0", String(repeating: "x", count: 64 * 1024), name: "tree/file"))
        let chain = try #require(b.stages[0].chain)
        func archive() -> Bool {
            let fd = open("/dev/null", O_WRONLY)
            defer { close(fd) }
            return Layers.tar(lower: chain, upper: nil, "/tree", top: "tree", to: fd)
        }
        #expect(archive())
        // (the layer's data shorter than its index says: the archive fails, no zeros in its place)
        try #require(truncate(b.dir + "/layers/" + diff, 16 * 1024) == 0)
        #expect(!archive())
    }

    @Test func scratchSparseArchive() throws {
        let b = Build.Builder()
        b.ctx = TestEnv.dir("sparse")
        b.sdir = TestEnv.dir("scratch")
        defer { Store.unpin("build") }
        let st = try b.fromStage("scratch", name: nil)
        let pax = entry("x", "24 GNU.sparse.size=4096\n") + entry("0", "")
        for tar in [entry("S", ""), pax, entry("V", "")] {
            try (tar + Data(count: 1024)).write(to: URL(fileURLWithPath: b.ctx + "/hole.tar"))
            var hash = SHA256()
            do {
                try b.copy(st, ["hole.tar", "/"], add: true, dry: false, &hash)
                Issue.record("accepted an unsupported tar entry")
            } catch {
                #expect(String(describing: error).contains(tar[156] == UInt8(ascii: "V") ? "unsupported tar entry" : "unsupported GNU sparse"))
            }
        }
    }

    @Test func scratchBuilds() throws {
        func buildStore(_ tag: String, _ ctx: String) throws -> String {
            let b = Build.Builder()
            try #require(b.main(["-t", tag, ctx]) == 0)
            return try #require(Store.imageDir(tag))
        }
        let meta = try buildStore("unit/empty:1", context(["Dockerfile": "FROM scratch\nENV X=y\n"]))
        #expect(Store.lower(ofImage: meta) == nil && Store.diffIDs(ofImage: meta).isEmpty)
        #expect(read(meta + "/chain") == "\n")
        let ctx = context([
            "Dockerfile": """
            FROM scratch AS src
            COPY <<A <<a /n/
            upper
            A
            lower
            a
            COPY unrelated /other
            FROM unit/empty:1 AS empty
            FROM empty
            COPY --from=src /n/* /copied/
            COPY --from=src /n /tree
            WORKDIR /work
            ADD files.tar ./

            """,
            "extra": "archive", "unrelated": "first",
        ])
        try #require(Store.run("/usr/bin/tar", ["--no-mac-metadata", "-cf", ctx + "/files.tar", "-C", ctx, "extra"]) == 0)
        let dir = try buildStore("unit/scratch:1", ctx)
        let chain = try #require(Store.lower(ofImage: dir))
        #expect(Store.diffIDs(ofImage: dir).count == 3)
        for (path, body) in [("/copied/A", "upper\n"), ("/copied/a", "lower\n"), ("/tree/A", "upper\n"), ("/tree/a", "lower\n"), ("/work/extra", "archive")] {
            #expect(Layers.read(lower: chain, upper: "", path) == body)
        }
        #expect(try buildStore("unit/scratch:2", ctx) == dir)
        func cacheKeys() throws -> Set<String> {
            Set(try FileManager.default.contentsOfDirectory(atPath: Build.Builder.cachePath("")))
        }
        let keys = try cacheKeys()
        try "second".write(toFile: ctx + "/unrelated", atomically: true, encoding: .utf8)
        #expect(try buildStore("unit/scratch:4", ctx) == dir)
        #expect(try cacheKeys().subtracting(keys).count == 1)  // only COPY unrelated
        let recipe = try #require(read(ctx + "/Dockerfile"))
        for name in ["upper", "lower"] {
            let changed = recipe.replacingOccurrences(of: name, with: "changed")
            try changed.write(toFile: ctx + "/Dockerfile", atomically: true, encoding: .utf8)
            let next = try buildStore("unit/scratch:3", ctx)
            let lower = try #require(Store.lower(ofImage: next))
            for path in ["/copied", "/tree"] {
                #expect(Layers.read(lower: lower, upper: "", path + "/A") == (name == "upper" ? "changed\n" : "upper\n"))
                #expect(Layers.read(lower: lower, upper: "", path + "/a") == (name == "lower" ? "changed\n" : "lower\n"))
            }
        }
    }

    @Test func stagePaths() throws {
        let b = Build.Builder()
        b.ctx = context(["dir/keep": "data", "dir/omit": "skip"])
        b.sdir = TestEnv.dir("stage")
        let st = try b.fromStage("scratch", name: nil)
        var hash = SHA256()
        try b.copy(st, ["--parents", "--exclude=omit", "dir", "/out/"], add: false, dry: false, &hash)
        #expect(Layers.read(lower: st.lower, upper: st.root, "/out/dir/keep") == "data")
        let store = try Build.Builder.stageStore(st)
        #expect(store.mode("/out/dir/omit") == 0)
        let paths = try Build.Builder.stubs(st, "/out/mount/sub")
        #expect(paths == ["/out/mount/sub", "/out/mount"])
        _ = try Build.Builder.layerDir(st, "/out/mount/sub")
        #expect(try Build.Builder.removeStubs(st, paths))
        #expect(store.mode("/out/mount") == 0 && store.mode("/out") != 0)
        #expect(!Store.exists(st.root + "/out"))
    }

    @Test func requiredStageStore() throws {
        let lower = try #require(Store.imageDir("unit/build-base:1").flatMap { Store.lower(ofImage: $0) })
        let b = Build.Builder()
        b.ctx = context(["file": "contents"])
        var st = Build.Stage(root: b.ctx + "/file/root", key: UUID().uuidString, chain: lower)
        #expect(throws: Failure.self) { try Build.Builder.resetRoot(&st) }
        st.root = b.ctx + "/root"
        try Build.Builder.resetRoot(&st)
        try FileManager.default.removeItem(atPath: st.root + "/names.db")
        var hash = SHA256()
        #expect(throws: Failure.self) { try b.copy(st, ["file", "/out/file"], add: false, dry: false, &hash) }
        #expect(throws: Failure.self) { try b.prepareMounts(st, [], script: nil) }
        #expect(throws: Failure.self) { try Build.Builder.cacheStore(&st) }
        #expect(!Store.exists(st.root + "/out"))
        #expect(!Store.exists(Build.Builder.cachePath(st.key)))
    }

    // a mode only the guest has (setuid, a 0555 directory) goes with a file a later stage copies
    @Test func copyFromKeepsRecordedModes() throws {
        let ctx = context([
            "Dockerfile": """
            FROM unit/build-base:1 AS first
            COPY --chmod=4755 tool /tool
            COPY --chmod=555 d/ /ro/

            FROM unit/build-base:1
            COPY --from=first /tool /tool
            COPY --from=first /ro /ro

            """,
            "tool": "t", "d/f": "f",
        ])
        #expect(try build(["-t", "unit/modes:1", ctx]) == 0)
        let (root, _) = image("unit/modes:1")
        func recorded(_ p: String) -> String? {
            var b = [CChar](repeating: 0, count: 16)
            let n = getxattr(p, "dev.tnayuki.dockless.mode", &b, b.count - 1, 0, XATTR_NOFOLLOW)
            return n > 0 ? String(decoding: b.prefix(n).map { UInt8(bitPattern: $0) }, as: UTF8.self) : nil
        }
        var st = stat()
        #expect(recorded("\(root)/tool") == "4755" && lstat("\(root)/tool", &st) == 0 && st.st_mode & 0o7000 == 0)  // not on the Mac
        #expect(recorded("\(root)/ro/f") == "555")
        // the same file with another mode only the guest has: the later COPY is no cache hit
        let df = "\(ctx)/Dockerfile"
        try read(df)!.replacingOccurrences(of: "--chmod=4755", with: "--chmod=6755").write(toFile: df, atomically: true, encoding: .utf8)
        #expect(try build(["-t", "unit/modes:2", ctx]) == 0)
        #expect(recorded("\(image("unit/modes:2").root)/tool") == "6755")
    }

    @Test func instructionsCopiesAndCache() throws {
        let ctx = context([
            "Dockerfile": """
            # syntax=docker/dockerfile:1
            ARG BASE=unit/build-base:1
            FROM $BASE AS first
            ARG WHO=nobody
            ENV GREETING="hello" OTHER=x
            LABEL l1="a b" l2=c
            WORKDIR /app
            RUN echo "$GREETING $WHO" > greeting && pwd > where
            RUN ["sh", "-c", "echo exec-form > exec"]
            COPY a.txt ./
            COPY --chmod=755 dir/ sub/
            COPY *.md docs/
            ADD bundle.tar unpacked/
            COPY <<EOF inline.txt
            inline $WHO
            EOF
            RUN <<EOF
            echo from-heredoc > heredoc
            EOF
            USER app
            EXPOSE 8080/tcp 9090
            VOLUME /data
            STOPSIGNAL SIGINT
            HEALTHCHECK --interval=5s --retries=4 CMD test -f greeting
            SHELL ["/bin/sh", "-c"]
            ENTRYPOINT ["/bin/echo"]
            CMD ["done"]

            FROM unit/build-base:1
            COPY --from=first /app/greeting /copied
            ONBUILD RUN echo triggered > onbuild

            """,
            "a.txt": "A\n", "dir/x.txt": "X\n", "one.md": "1", "two.md": "2", "skip.md": "s", ".dockerignore": "skip.md\n",
        ])
        _ = Store.lines("/usr/bin/tar", ["-cf", "\(ctx)/bundle.tar", "-C", ctx, "a.txt"])
        #expect(try build(["-t", "unit/built:1", "--target", "first", "--build-arg", "WHO=tester", ctx]) == 0)
        let (root, cfg) = image("unit/built:1")
        #expect(read("\(root)/app/greeting") == "hello tester\n" && read("\(root)/app/where")?.hasSuffix("/app\n") == true)
        #expect(read("\(root)/app/exec") == "exec-form\n" && read("\(root)/app/heredoc") == "from-heredoc\n" && read("\(root)/app/inline.txt") == "inline tester\n")
        #expect(read("\(root)/app/a.txt") == "A\n" && read("\(root)/app/sub/x.txt") == "X\n" && read("\(root)/app/unpacked/a.txt") == "A\n")
        #expect(read("\(root)/app/docs/one.md") == "1" && read("\(root)/app/docs/skip.md") == nil)
        var st = stat()
        #expect(lstat("\(root)/app/sub/x.txt", &st) == 0 && st.st_mode & 0o777 == 0o755)
        #expect(cfg["User"] as? String == "app" && cfg["WorkingDir"] as? String == "/app" && cfg["StopSignal"] as? String == "SIGINT")
        #expect(cfg["Entrypoint"] as? [String] == ["/bin/echo"] && cfg["Cmd"] as? [String] == ["done"])
        #expect((cfg["Labels"] as? [String: String])?["l1"] == "a b" && (cfg["Labels"] as? [String: String])?["base"] == "1")
        #expect((cfg["ExposedPorts"] as? [String: Any])?.keys.sorted() == ["8080/tcp", "9090/tcp"] && (cfg["Volumes"] as? [String: Any])?["/data"] != nil)
        let hc = cfg["Healthcheck"] as? [String: Any]
        #expect(hc?["Test"] as? [String] == ["CMD-SHELL", "test -f greeting"] && hc?["Retries"] as? Int == 4 && hc?["Interval"] as? Int == 5_000_000_000)
        #expect((cfg["Env"] as? [String])?.contains("GREETING=hello") == true)

        // the same again: every step from the cache (a RUN that would fail now is never run)
        let first = Store.imageDir("unit/built:1")
        #expect(try build(["-t", "unit/built:1", "--target", "first", "--build-arg", "WHO=tester", ctx]) == 0)
        #expect(Store.imageDir("unit/built:1") == first)
        // the whole file: the last stage, a COPY --from the first, an ONBUILD kept for children
        #expect(try build(["-t", "unit/built:2", "--build-arg", "WHO=tester", "--no-cache", ctx]) == 0)
        let (root2, cfg2) = image("unit/built:2")
        #expect(read("\(root2)/copied") == "hello tester\n" && cfg2["OnBuild"] as? [String] == ["RUN echo triggered > onbuild"])
        // a child of it runs the trigger right after its FROM (the stand-in runs a step in the stage's own root:
        // the trigger's file is looked for in the image, not by the next step)
        let child = context(["Dockerfile": "FROM unit/built:2\nRUN echo ok > child\n"])
        #expect(try build(["-t", "unit/built:3", child]) == 0)
        let root3 = image("unit/built:3").root
        #expect(read("\(root3)/onbuild") == "triggered\n" && read("\(root3)/child") == "ok\n" && image("unit/built:3").config["OnBuild"] == nil)
    }

    // a build all from the cache is the same image, a second later too; a step run again (--no-cache)
    // makes a new snapshot, and an image made on the old one is not named for the new one
    @Test func imageIDFollowsTheSnapshot() throws {
        let ctx = context(["Dockerfile": "FROM unit/build-base:1\nRUN od -An -N8 -tx1 /dev/urandom > rnd\nARG L=a\nLABEL l=$L\n"])
        func rnd(_ tag: String) -> String? { read("\(image(tag).root)/rnd") }
        #expect(try build(["-t", "unit/snap:a", ctx]) == 0)
        let a = Store.imageDir("unit/snap:a")
        let first = rnd("unit/snap:a")
        sleep(1)
        #expect(try build(["-t", "unit/snap:a", ctx]) == 0)
        #expect(Store.imageDir("unit/snap:a") == a && rnd("unit/snap:a") == first)
        #expect(try build(["-t", "unit/snap:b", "--no-cache", "--build-arg", "L=b", ctx]) == 0)
        #expect(rnd("unit/snap:b") != first)
        #expect(try build(["-t", "unit/snap:a2", ctx]) == 0)
        #expect(Store.imageDir("unit/snap:a2") != a && rnd("unit/snap:a2") == rnd("unit/snap:b") && rnd("unit/snap:a") == first)
        // WORKDIR as expanded: a directory of its own for each value
        let wd = context(["Dockerfile": "FROM unit/build-base:1\nARG D=a\nWORKDIR /$D\nWORKDIR /\n"])
        #expect(try build(["-t", "unit/wd:a", wd]) == 0)
        #expect(try build(["-t", "unit/wd:b", "--build-arg", "D=b", wd]) == 0)
        #expect(Store.exists("\(image("unit/wd:b").root)/b") && !Store.exists("\(image("unit/wd:b").root)/a"))
    }

    @Test func storeArchives() throws {
        let lower = try #require(Store.imageDir("unit/build-base:1").flatMap { Store.lower(ofImage: $0) })
        let b = Build.Builder()
        b.ctx = context([:])
        var bytes = Data(count: 140000)
        bytes.withUnsafeMutableBytes { arc4random_buf($0.baseAddress!, $0.count) }
        try bytes.write(to: URL(fileURLWithPath: b.ctx + "/file"))
        var st = Build.Stage(root: b.ctx + "/stage", chain: lower)
        try Build.Builder.resetRoot(&st)
        try #require(chmod(b.ctx + "/file", 0o751) == 0)
        try #require(symlink("file", b.ctx + "/link") == 0)
        try Data([1]).write(to: URL(fileURLWithPath: b.ctx + "/BZhello"))
        for (ext, flags) in [("tar", []), ("tar.gz", ["-z"]), ("tar.bz2", ["-j"]), ("tar.xz", ["-J"]), ("tar.zst", ["--zstd"])] {
            let name = "bundle." + ext
            let src = b.ctx + "/" + name
            let args = flags + ["--no-mac-metadata", "--no-xattrs", "-cf", src, "-C", b.ctx, "BZhello", "file", "link"]
            try #require(Store.run("/usr/bin/tar", args) == 0)
            if ext == "tar.bz2" || ext == "tar.xz" {
                // A member boundary inside the file, with the next header already buffered.
                let tar = b.ctx + "/plain"
                try #require(Store.run("/usr/bin/tar", Array(args.dropFirst()).map { $0 == src ? tar : $0 }) == 0)
                let data = try Data(contentsOf: URL(fileURLWithPath: tar))
                var members = Data()
                var parts = [data.prefix(2000), data.dropFirst(2000)]
                if ext == "tar.bz2" { parts.insert(Data(), at: 0) }
                for part in parts {
                    if ext == "tar.bz2" {
                        try part.write(to: URL(fileURLWithPath: tar))
                        try #require(Store.run("/usr/bin/bzip2", ["-f", tar]) == 0)
                        members += try Data(contentsOf: URL(fileURLWithPath: tar + ".bz2"))
                    } else {
                        members += try (part as NSData).compressed(using: .lzma) as Data
                        members += Data(count: members.count < 65536 ? 65536 : 4)
                    }
                }
                try members.write(to: URL(fileURLWithPath: src))
            }
            var hash = SHA256()
            try b.copy(st, [name, "/\(ext)/"], add: true, dry: false, &hash)
            #expect(Layers.stat(lower: lower, upper: st.root, "/\(ext)/BZhello")?.size == 1)
            let file = try #require(Layers.stat(lower: lower, upper: st.root, "/\(ext)/file"))
            #expect(file.mode & 0o777 == 0o751 && file.size == 140000)
            #expect(Layers.stat(lower: lower, upper: st.root, "/\(ext)/link")?.link == "file")
            let out = b.ctx + "/out." + ext
            try #require(Layers.export(lower: lower, upper: st.root, "/\(ext)/file", to: out))
            #expect(try Data(contentsOf: URL(fileURLWithPath: out)) == bytes)
            var sb = stat()
            try #require(stat(src, &sb) == 0)
            if ext == "tar.xz" {
                try #require(truncate(src, sb.st_size - 1) == 0)
                #expect(throws: Failure.self) { try b.copy(st, [name, "/padding/"], add: true, dry: false, &hash) }
                sb.st_size -= 4
            }
            try #require(truncate(src, ext == "tar" ? 16 : sb.st_size - 4) == 0)
            #expect(throws: Failure.self) { try b.copy(st, [name, "/bad/"], add: true, dry: false, &hash) }
        }
    }

    @Test func cacheOrder() {
        var a = Build.Mount(type: "cache", target: "/a", id: "a", sharing: "locked", readonly: false)
        var b = Build.Mount(type: "cache", target: "/b", id: "b", sharing: "shared", readonly: false)
        let keys = Build.Builder.cacheOrder([a, b]).map { $0.0 }
        a.sharing = "shared"
        b.sharing = "locked"
        #expect(Build.Builder.cacheOrder([b, a]).map { $0.0 } == keys)
        b.id = a.id
        #expect(Build.Builder.cacheOrder([a, b]).map { $0.1.sharing } == ["locked"])
    }

    @Test func cacheLayouts() throws {
        let b = Build.Builder()
        b.dir = TestEnv.dir("build")
        let lower = try #require(Store.imageDir("unit/build-base:1").flatMap { Store.lower(ofImage: $0) })
        var st = Build.Stage(root: b.dir + "/stage", chain: lower)
        try Build.Builder.resetRoot(&st)
        var m = Build.Mount(type: "cache", target: "/cache", id: UUID().uuidString, sharing: "locked", readonly: false)
        let paths = Store.cachePaths(m.id)
        Store.mkdirs(paths.old)
        try "kept".write(toFile: paths.old + "/entry", atomically: true, encoding: .utf8)
        let locked = try b.prepareMounts(st, [m], script: nil)
        defer { locked.undo.reversed().forEach { $0() } }
        #expect(locked.volumes == [paths.old + ":/cache"])
        #expect(read(paths.old + "/entry") == "kept")
        #expect(!Store.exists(paths.store))
        let fd = open(paths.old + ".lock", O_RDWR)
        try #require(fd >= 0)
        defer { close(fd) }
        #expect(flock(fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK)
        m.sharing = "private"
        let other = try b.prepareMounts(st, [m], script: nil)
        let tmp = String(other.volumes[0].prefix { $0 != ":" })
        #expect(tmp != paths.old && Layers.isStore(tmp))
        other.undo.reversed().forEach { $0() }
        #expect(!Store.exists(tmp))

        m.id = UUID().uuidString
        m.sharing = "shared"
        let fresh = Store.cachePaths(m.id)
        for target in ["/bad:path", "/cache/child"] {
            var bad = m
            bad.target = target
            #expect(throws: Failure.self) { try b.prepareMounts(st, [m, bad], script: nil) }
            #expect(!Store.exists(fresh.store))
        }
        let made = try b.prepareMounts(st, [m], script: nil)
        #expect(made.volumes == [fresh.store + ":/cache"])
        let again = try b.prepareMounts(st, [m], script: nil)
        #expect(again.volumes == made.volumes)
        #expect(!Store.exists(fresh.old))
        #expect(throws: Failure.self) { try b.makeCache(m, at: fresh.store) }
        #expect(Layers.isStore(fresh.store))
    }

    @Test func mountsAndSecrets() throws {
        let secret = "\(TestEnv.dir("secret"))/token"
        try "s3cret".write(toFile: secret, atomically: true, encoding: .utf8)
        let ctx = context([
            "Dockerfile": """
            FROM unit/build-base:1
            RUN --mount=type=cache,target=/cache,id=unit-cache --mount=type=tmpfs,target=/scratch --mount=type=secret,id=tok,env=TOKEN \\
                echo "len ${#TOKEN}" > secretlen
            RUN --mount=type=bind,source=.,target=/ctx --network=none true

            """
        ])
        #expect(try build(["-t", "unit/mounts:1", "--secret", "id=tok,src=\(secret)", ctx]) == 0)
        let root = image("unit/mounts:1").root
        #expect(read("\(root)/secretlen") == "len 6\n")
        #expect(!FileManager.default.fileExists(atPath: "\(root)/cache") && !FileManager.default.fileExists(atPath: "\(root)/scratch"))  // mount points do not stay
        #expect(!FileManager.default.fileExists(atPath: "\(root)/run/secrets"))
        // a required secret not given, an ssh mount: refused
        let missing = context(["Dockerfile": "FROM unit/build-base:1\nRUN --mount=type=secret,id=nope,required=true true\n"])
        #expect(throws: (any Error).self) { try build([missing]) }
        let ssh = context(["Dockerfile": "FROM unit/build-base:1\nRUN --mount=type=ssh true\n"])
        #expect(throws: (any Error).self) { try build([ssh]) }
    }

    @Test func failuresAndOptions() throws {
        let failing = context(["Dockerfile": "FROM unit/build-base:1\nRUN exit 7\n"])
        #expect(throws: (any Error).self) { try build(["-t", "unit/fail:1", failing]) }
        #expect(Store.imageDir("unit/fail:1") == nil)
        let amd = context(["Dockerfile": "FROM --platform=linux/amd64 unit/build-base:1\n"])
        #expect(throws: (any Error).self) { try build([amd]) }
        let named = context(["Containerfile.alt": "FROM unit/build-base:1\nRUN touch alt\n"])
        #expect(try build(["-f", "\(named)/Containerfile.alt", "-t", "unit/alt:1", named]) == 0)
        #expect(FileManager.default.fileExists(atPath: "\(image("unit/alt:1").root)/alt"))
        #expect(throws: (any Error).self) { try build(["--bogus", named]) }
        #expect(throws: (any Error).self) { try build(["-t"]) }
        let url = context(["Dockerfile": "FROM unit/build-base:1\nADD git@github.com:o/r.git /src\n"])
        #expect(throws: (any Error).self) { try build([url]) }
        let scratch = context(["Dockerfile": "FROM scratch\nCOPY f /f\n", "f": "in scratch"])
        #expect(try build(["-t", "unit/scratch:1", scratch]) == 0)
        #expect(read("\(image("unit/scratch:1").root)/f") == "in scratch")
    }

    @Test func addFromAURL() throws {
        // a one-request HTTP server on loopback
        let s = socket(AF_INET, SOCK_STREAM, 0)
        var a = sockaddr_in()
        a.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        a.sin_family = sa_family_t(AF_INET)
        a.sin_addr.s_addr = inet_addr("127.0.0.1")
        var l = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(s, $0, l) } }
        _ = withUnsafeMutablePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(s, $0, &l) } }
        listen(s, 4)
        let port = Int(UInt16(bigEndian: a.sin_port))
        Thread.detachNewThread {
            for _ in 0..<4 {
                let c = accept(s, nil, nil)
                if c < 0 { return }
                var b = [UInt8](repeating: 0, count: 4096)
                _ = Darwin.read(c, &b, b.count)
                let r = "HTTP/1.1 200 OK\r\nContent-Length: 7\r\nConnection: close\r\n\r\nfetched"
                _ = r.withCString { write(c, $0, strlen($0)) }
                close(c)
            }
        }
        defer { close(s) }
        let sum = Store.sha256(Data("fetched".utf8))
        let ctx = context(["Dockerfile": "FROM unit/build-base:1\nADD --checksum=sha256:\(sum) http://127.0.0.1:\(port)/file.txt /dl/\n"])
        #expect(try build(["-t", "unit/url:1", ctx]) == 0)
        #expect(read("\(image("unit/url:1").root)/dl/file.txt") == "fetched")
        let bad = context(["Dockerfile": "FROM unit/build-base:1\nADD --checksum=sha256:\(String(repeating: "0", count: 64)) http://127.0.0.1:\(port)/f /f\n"])
        #expect(throws: (any Error).self) { try build([bad]) }
    }

    // steps over the base's chain, each step's changes a layer of its own, the image naming
    // its diff IDs; the cache gives the same image again; a sweep keeps what the cache names, a prune not
    // RUN's ids under USER as a container's: a uid's group its passwd line's, a group by its name
    @Test func runAsUsersIDs() throws {
        TestEnv.image(
            "unit/ids-base:1",
            files: ["etc/passwd": "root:x:0:0::/root:/bin/sh\nweb:x:33:34::/var/www:/bin/sh\n", "etc/group": "root:x:0:\nwww:x:50:\n"],
            config: ["Env": ["PATH=/usr/bin:/bin"], "WorkingDir": "/"])
        let ctx = context([
            "Dockerfile": """
            FROM unit/ids-base:1
            USER 33
            RUN echo $STANDIN_IDS > uid
            USER web:www
            RUN echo $STANDIN_IDS > named
            USER 33:50
            RUN echo $STANDIN_IDS > both

            """
        ])
        #expect(try build(["-t", "unit/ids:1", ctx]) == 0)
        let (root, _) = image("unit/ids:1")
        #expect(read("\(root)/uid") == "33:33:33:34:34:34\n")
        #expect(read("\(root)/named") == "33:33:33:50:50:50\n")
        #expect(read("\(root)/both") == "33:33:33:50:50:50\n")
    }

    @Test func buildsOnLayers() throws {
        let base = TestEnv.image("unit/layered-base:1", files: ["etc/os": "base\n", "srv/keep": "k"])
        let ctx = context([
            "Dockerfile": """
            FROM unit/layered-base:1
            COPY --chown=app f /srv/f
            WORKDIR /srv/w
            RUN echo ran > ran.txt
            USER app

            """,
            "f": "from the context",
        ])
        #expect(try build(["-t", "unit/on-layers:1", ctx]) == 0)
        let dir = Store.imageDir("unit/on-layers:1")!
        #expect(Store.lower(ofImage: dir) != nil && !Store.exists("\(dir)/rootfs"))
        let diffs = Store.diffIDs(ofImage: dir)
        #expect(diffs.count == 3 && diffs.first == Store.diffIDs(ofImage: "\(Store.home)/i/\(base)").first)  // the base's, COPY's, RUN's (WORKDIR's directory with it)
        let (root, cfg) = image("unit/on-layers:1")
        #expect(read("\(root)/srv/f") == "from the context" && read("\(root)/etc/os") == "base\n")
        // (the stand-in runs a step in the stage's own root, the image's files out of its sight: whiteouts are LayerTests')
        #expect(read("\(root)/srv/w/ran.txt") == "ran\n" && read("\(root)/srv/keep") == "k")
        var b = [CChar](repeating: 0, count: 32)
        let n = getxattr("\(root)/srv/f", "dev.tnayuki.dockless.owner", &b, b.count - 1, 0, XATTR_NOFOLLOW)
        #expect(n > 0 && String(decoding: b.prefix(n).map { UInt8(bitPattern: $0) }, as: UTF8.self) == "1000:1000")  // app, from the base's passwd
        #expect(cfg["User"] as? String == "app" && cfg["WorkingDir"] as? String == "/srv/w")
        // all from the cache: the same image
        #expect(try build(["-t", "unit/on-layers:2", ctx]) == 0)
        #expect(Store.imageDir("unit/on-layers:2") == dir)
        // removed images: the cache's chains stay; a prune takes them
        #expect(Store.removeImage("unit/on-layers:1") && Store.removeImage("unit/layered-base:1"))
        #expect(!(((try? FileManager.default.contentsOfDirectory(atPath: "\(Store.home)/chains")) ?? []).isEmpty))
        let pruned = Store.pruneBuildCache()
        #expect(!((pruned["CachesDeleted"] as? [String]) ?? []).isEmpty)
        let left = ((try? FileManager.default.contentsOfDirectory(atPath: "\(Store.home)/chains")) ?? []).filter(Store.isID)
        #expect(left.allSatisfy { c in Store.chainIDs(diffs).contains("sha256:\(c)") } == false || left.isEmpty)
    }
}
