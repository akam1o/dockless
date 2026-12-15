import Darwin
import DocklessKit
import Foundation

extension Build.Builder {
    // an empty tree (the source an image with no layers gives)
    static func emptyRoot(in dir: String) throws -> String {
        let root = "\(dir)/empty"
        Store.mkdirs(root)
        guard chmod(root, 0o755) == 0 else { throw Failure("cannot set stage root mode at \(root)") }
        return root
    }
    // a chain's tree as a directory (a COPY --from's source), written out once per build
    static func chainRoot(_ lw: String, in dir: String) throws -> String {
        let out = "\(dir)/chain-\((lw as NSString).lastPathComponent.prefix(16))"
        if Store.exists("\(out)/.done") { return "\(out)/root" }
        Store.rmrf(out)
        Store.mkdirs("\(out)/root")
        guard Layers.export(lower: lw, upper: nil, "/", to: "\(out)/root") else { throw Failure("\(lw): could not be written out") }
        FileManager.default.createFile(atPath: "\(out)/.done", contents: nil)
        return "\(out)/root"
    }
    // a step's result, by its key: the stage's chain and diff IDs (lines: the chain's ID or "-", then the diff IDs)
    static func cachePath(_ key: String) -> String { "\(Store.home)/b/lcache/\(key)" }
    static func cacheHit(_ st: inout Stage) throws -> Bool {
        do {
            let l = ((try? String(contentsOfFile: cachePath(st.key), encoding: .utf8)) ?? "").split(separator: "\n").map(String.init)
            guard let top = l.first, top == "-" || Store.isID(top) else { return false }
            let lower = top == "-" ? nil : "\(Store.home)/chains/\(top)"
            let diffs = Array(l.dropFirst())
            // (its chain and layers still here, pinned while the lock says no sweep runs: a prune may have taken them)
            let here = Store.withLayersLock(exclusive: false) { () -> Bool in
                guard lower.map(Layers.chainOK) ?? true, diffs.allSatisfy({ Store.exists("\(Store.home)/layers/\($0.dropFirst(7))") }) else { return false }
                Store.pin(st.pin, lower.map { [$0] } ?? [], layers: diffs)
                return true
            }
            guard here else { return false }
            st.chain = lower
            try resetRoot(&st)
            st.diffs = diffs
            st.snap = st.key
            return true
        }
    }
    // a new snapshot for the key: the image times kept for the old one go with it
    static func cacheStore(_ st: inout Stage) throws {
        Store.rmrf(createdDir(st.key))
        try commit(&st)
        Store.mkdirs("\(Store.home)/b/lcache")
        let top = st.chain.map { ($0 as NSString).lastPathComponent } ?? "-"
        try ([top] + st.diffs).joined(separator: "\n").appending("\n").write(toFile: cachePath(st.key), atomically: true, encoding: .utf8)
        st.snap = st.key
    }
    // The root holds only the changes since the last commit.
    static func resetRoot(_ st: inout Stage) throws {
        st.lower = try Store.effectiveLower(st.chain)
        Store.removeRoot(st.root)
        guard mkdir(st.root, 0o755) == 0, chmod(st.root, 0o755) == 0 else { throw Failure("cannot make stage root at \(st.root)") }
        if !Layers.createStore(st.root, dev: false) { throw Failure("cannot create stage store at \(st.root)") }
    }
    static func stageStore(_ st: Stage) throws -> Layers.Stage {
        guard !st.lower.isEmpty else { throw Failure("missing lower table for stage at \(st.root)") }
        return try Layers.Stage(lower: st.lower, upper: st.root)
    }
    // what a stage changed (its root) made a layer on its chain, the root then empty
    static func commit(_ st: inout Stage) throws {
        if try stageStore(st).isEmpty { return }
        let chains = "\(Store.home)/chains"
        Store.mkdirs(chains)
        Store.mkdirs("\(Store.home)/layers")
        // (made and pinned in one hold of the lock: a sweep never sees the chain unpinned)
        let w = try Store.withLayersLock(exclusive: false) { () throws -> (diff: String, chain: String) in
            let w = try Layers.commit(parent: st.chain, upper: st.root, chains: chains)
            Store.pin(st.pin, [w.chain], layers: [w.diff])  // (until the build is done)
            return w
        }
        st.diffs.append("sha256:\(w.diff)")
        st.chain = "\(chains)/\(w.chain)"
        try resetRoot(&st)
    }
    // a directory made in the stage, the image’s directories on the way copied up
    static func layerDir(_ st: Stage, _ guest: String) throws -> String? {
        _ = try stageStore(st)
        return Layers.up(lower: st.lower, upper: st.root, guest.isEmpty ? "/" : guest, mkdirs: true)
    }
    static func createdDir(_ snap: String) -> String { "\(Store.home)/b/created/\(snap)" }

    func scratch(_ prefix: String) -> String {
        serial += 1
        return "\(dir)/\(prefix)\(serial)"
    }

    // a --from: an earlier stage (by name or number) or an image; its root, and what to key a step on
    // (and its chain, where it has one: a name store's COPY --from reads it, not the tree written out)
    func sourceRoot(_ from: String?, export: Bool = true) throws -> (root: String, key: String, lower: String?) {
        guard let from else { return (ctx, "", nil) }
        if let s = stages.firstIndex(where: { $0.name == from.lowercased() }) ?? Int(from).flatMap({ $0 >= 0 && $0 < stages.count ? $0 : nil }) {
            try Self.commit(&stages[s])  // (its tree written out from its chain)
            if let lw = stages[s].chain { return (export ? try Self.chainRoot(lw, in: dir) : "", stages[s].key, lw) }
            return (try Self.emptyRoot(in: dir), stages[s].key, nil)
        }
        let idir = try Registry.image(from, arch: targetArch)
        guard let lw = Store.lower(ofImage: idir) else { return (try Self.emptyRoot(in: dir), (idir as NSString).lastPathComponent, nil) }
        return (export ? try Self.chainRoot(lw, in: dir) : "", (idir as NSString).lastPathComponent, lw)
    }
    // a path inside such a root, refusing ".." and links on the way and at the end (a stage's link must
    // not mount or copy the Mac's files)
    static func inside(_ root: String, _ path: String) throws -> String {
        let rel = String(cleanPath(path).dropFirst())
        guard let p = Store.beneath(root, rel) else { throw Failure("\(path): leaves its root") }
        var sb = stat()
        if !rel.isEmpty && lstat(p, &sb) == 0 && (sb.st_mode & S_IFMT) == S_IFLNK { throw Failure("\(path): is a symbolic link") }
        return p
    }
}
