import Darwin
import DocklessKit
import Foundation

extension Build.Builder {
    // FileOp evaluates symbolic modes with umask zero. Darwin's setmode()
    // also changes the process signal mask when called on a worker thread.
    struct CopyMode {
        private var changes: [(who: mode_t, op: Character, permissions: Substring)] = []

        init(_ text: String) throws {
            let invalid = Failure("LLB: invalid chmod \(text)")
            for var clause in text.split(separator: ",", omittingEmptySubsequences: false) {
                var who: mode_t = 0
                while let c = clause.first, "ugoa".contains(c) {
                    who |= c == "u" ? 0o4700 : c == "g" ? 0o2070 : c == "o" ? 0o007 : 0o6777
                    clause = clause.dropFirst()
                }
                if who == 0 { who = 0o6777 }
                guard !clause.isEmpty else { throw invalid }
                while let op = clause.first {
                    guard "+-=".contains(op) else { throw invalid }
                    clause = clause.dropFirst()
                    let permissions = clause.prefix { "rwxXstugo".contains($0) }
                    changes.append((who, op, permissions))
                    clause = clause.dropFirst(permissions.count)
                }
            }
        }

        func apply(_ original: mode_t) -> mode_t {
            let executable = original & S_IFMT == S_IFDIR || original & 0o111 != 0
            var mode = original & 0o7777
            for (who, op, permissions) in changes {
                var mask = who
                var bits: mode_t = 0
                for c in permissions {
                    switch c {
                    case "r": bits |= 0o444
                    case "w": bits |= 0o222
                    case "x": bits |= 0o111
                    case "X": if executable { bits |= 0o111 }
                    case "s": bits |= 0o6000
                    case "t" where who != 0o007:
                        mask |= 0o1000
                        bits |= 0o1000
                    case "u", "g", "o":
                        let shift = c == "u" ? 6 : c == "g" ? 3 : 0
                        bits |= ((mode >> shift) & 7) * 0o111
                    default: break
                    }
                }
                if op == "=" { mode &= ~mask }
                if op == "-" { mode &= ~(bits & mask) } else { mode |= bits & mask }
            }
            return mode
        }
    }

    // Remote contexts are often named "context" regardless of the archive format.
    private static func archiveHeader(_ path: String) throws -> Bool {
        let file = try FileHandle(forReadingFrom: URL(fileURLWithPath: path))
        defer { try? file.close() }
        let header = try file.read(upToCount: 512) ?? Data()
        return header.starts(with: [0x1f, 0x8b]) || header.starts(with: [0x42, 0x5a, 0x68])
            || header.starts(with: [0xfd, 0x37, 0x7a, 0x58, 0x5a, 0]) || header.starts(with: [0x28, 0xb5, 0x2f, 0xfd])
            || header.dropFirst(257).starts(with: "ustar".utf8)
    }

    // A named user and group each specify the FileOp input containing
    // their account database. An ID, including zero, needs no lookup.
    private func fileOwner(_ item: LLBMessage, _ field: Int, inputs: [Int], current: Int, stage: Stage) throws -> (uid: Int, gid: Int)? {
        guard !item.all(field).isEmpty else { return nil }
        let owner = try item.message(field)
        try owner.check([1, 2])
        var uid = 0
        var gid = 0
        for n in [1, 2] where !owner.all(n).isEmpty {
            let option = try owner.message(n)
            try option.check([1], [2])
            if option.hasInt(2) {
                guard option.all(1).isEmpty else { throw Failure("LLB: ambiguous file owner") }
                gid = option.int(2)
                if n == 1 { uid = gid }
            } else {
                let named = try option.message(1)
                try named.check([1], [2])
                let name = try named.text(1)
                let index = named.int(2)
                let source: Stage
                if inputs.indices.contains(index) {
                    source = stages[inputs[index]]
                } else if index == current {
                    source = stage
                } else {
                    throw Failure("LLB: invalid file owner input")
                }
                let accounts = Run.Accounts(source.root, lower: source.lower)
                if n == 1 {
                    guard let ids = accounts.ids(name) else { throw Failure("LLB: unknown user \(name)") }
                    (uid, gid) = ids
                } else {
                    guard let id = accounts.groupID(name) else { throw Failure("LLB: unknown group \(name)") }
                    gid = id
                }
            }
            guard UInt32(exactly: uid) != nil, UInt32(exactly: gid) != nil else { throw Failure("LLB: invalid file owner") }
        }
        return (uid, gid)
    }

    // Expand one component at a time using the image index. A literal source
    // that is missing is an error even if an empty wildcard is permitted.
    // With the stage's upper, a directory on the way that is a link is listed
    // where it leads (its matches named there, each path once), as BuildKit
    // resolves them.
    static func copyPaths(_ path: String, chain: String, upper: String? = nil, first: Bool, allowEmpty: Bool) throws -> [String] {
        func wildcard(_ s: String) -> Bool { s.contains { "*?[".contains($0) } }
        guard wildcard(path) else { return [path] }
        var paths = ["/"]
        for component in path.split(separator: "/").map(String.init) {
            var next: [String] = []
            var seen = Set<[UInt8]>()  // (by bytes: Linux names that Unicode calls equal are two)
            for var dir in paths {
                if let upper { dir = try Layers.resolve(lower: chain, upper: upper, dir, last: true) }
                guard seen.insert(Array(dir.utf8)).inserted else { continue }
                let names = try Layers.copyNames(chain, dir, matching: component, firstLayer: first)
                for name in names.sorted(by: { $0.utf8.lexicographicallyPrecedes($1.utf8) }) {
                    next.append(dir == "/" ? "/" + name : dir + "/" + name)
                }
            }
            paths = next
        }
        if paths.isEmpty && !allowEmpty { throw Failure("LLB: no matches for \(path)") }
        return paths
    }

    private func applyCopy(_ item: LLBMessage, _ path: String, from src: Stage, to st: Stage, owner: (uid: Int, gid: Int)?) throws {
        try item.check([1, 2, 3, 12, 13, 15, 16], [4, 5, 6, 7, 8, 9, 10, 11])
        let dest = try item.text(2)
        guard dest.hasPrefix("/"), item.int(11) == -1, (-1...0o7777).contains(item.int(4)) else { throw Failure("LLB: unsupported copy options") }
        let first = st.chain == nil
        let include = try item.all(12).map(LLBMessage.string).compactMap(Self.pattern)
        let exclude = try item.all(13).map(LLBMessage.string).compactMap(Self.pattern)
        for raw in item.all(16) {
            let required = try LLBMessage.string(raw)
            guard required.hasPrefix("/"), !include.isEmpty else { throw Failure("LLB: invalid required path") }
            _ = try Layers.copySource(src.lower, required, firstLayer: first, dry: false)
        }
        let mode = item.int(4)
        let symbolic = try item.all(15).isEmpty ? "" : item.text(15)
        let change = try symbolic.isEmpty ? nil : CopyMode(symbolic)
        let paths = try item.int(9) == 0 ? [path] : Self.copyPaths(path, chain: src.lower, upper: src.root, first: first, allowEmpty: item.int(10) != 0)
        // BuildKit's paths: links on the way followed inside the root (the source's last one when it
        // follows links; the destination's always), the source then named by what was asked for
        func resolved(_ st: Stage, _ p: String, last: Bool) throws -> String { try Layers.resolve(lower: st.lower, upper: st.root, p, last: last) }
        let follow = item.int(5) != 0
        for asked in paths {
            // Excluded entries must exist, but need not be representable in a
            // scratch layer. Keep walking directories for pattern exceptions.
            let base = (asked as NSString).lastPathComponent
            let match = try resolved(src, Self.cleanPath(asked), last: follow)
            let excluded = Self.matches(exclude, base)
            let source = try Layers.copySource(src.lower, match, firstLayer: first && !excluded, dry: false)
            guard !source.directory || item.int(6) != 0 else { throw Failure("LLB: directory copy needs dirCopyContents") }
            if excluded && !source.directory { continue }
            if item.int(7) != 0 && !source.directory {
                let tar = scratch("archive")
                defer { unlink(tar) }
                guard Layers.export(lower: src.lower, upper: nil, match, to: tar) else { throw Failure("LLB: cannot export copy source") }
                var info = stat()
                if lstat(tar, &info) == 0, info.st_mode & S_IFMT == S_IFREG, try Self.archiveHeader(tar) {
                    let into = try resolved(st, Self.cleanPath(dest), last: true)
                    guard try Self.layerDir(st, into) != nil else { throw Failure("LLB: invalid archive destination") }
                    try Layers.put(lower: st.lower, upper: st.root, into, tar: tar, owner: owner ?? (first ? (0, 0) : nil))
                    continue
                }
            }
            let store = try Self.stageStore(st)
            var target = try resolved(st, Self.cleanPath(dest), last: true)
            if !source.directory && (dest.hasSuffix("/") || store.mode(target) & UInt32(S_IFMT) == UInt32(S_IFDIR)) {
                target = Self.cleanPath(base, base: target)
            }
            let parent = (target as NSString).deletingLastPathComponent
            guard try Self.layerDir(st, parent) != nil else { throw Failure("LLB: invalid copy destination \(dest)") }
            var filter: Layers.CopyFilter?
            if !include.isEmpty || !exclude.isEmpty || change != nil || mode >= 0 {
                filter = { rel, original in
                    if !rel.isEmpty && ((!include.isEmpty && !Self.matches(include, rel)) || Self.matches(exclude, rel)) { return -1 }
                    if let change { return Int32(change.apply(original)) }
                    return mode < 0 ? Int32(original & 0o7777) : Int32(mode)
                }
            }
            try copyLayer(st, store: store, chain: src.lower, path: match, isDir: source.directory, to: target, owner: owner, filter: filter)
        }
    }

    func applyFiles(_ actions: [Data], inputs: [Int], to st: Stage) throws {
        for (i, raw) in actions.enumerated() {
            let action = try LLBMessage(raw)
            try action.check([4, 5, 6], [1, 2, 3])
            let kinds = (4...6).filter { !action.all($0).isEmpty }
            guard kinds.count == 1, i == 0 || action.int(1) == inputs.count + i - 1,
                action.int(3) == (i == actions.count - 1 ? 0 : -1)
            else { throw Failure("LLB: unsupported FileOp dependency or output") }
            let item = try action.message(kinds[0])
            let path = try item.text(1)
            guard path.hasPrefix("/") else { throw Failure("LLB: relative path") }
            let owner = try fileOwner(item, kinds[0] == 4 ? 3 : 4, inputs: inputs, current: action.int(1), stage: st)
            if kinds[0] == 4 {
                let index = action.int(2)
                guard inputs.indices.contains(index) else { throw Failure("LLB: invalid copy input") }
                try applyCopy(item, path, from: stages[inputs[index]], to: st, owner: owner)
                continue
            }
            try item.check(kinds[0] == 5 ? [1, 3, 4] : [1, 4], kinds[0] == 5 ? [2, 5] : [2, 3, 5])
            guard (0...0o7777).contains(item.int(2)), item.int(5) == -1 else { throw Failure("LLB: unsupported mode or timestamp") }
            let mode = mode_t(item.int(2))
            let store = try Self.stageStore(st)
            let parent = (path as NSString).deletingLastPathComponent
            if item.int(3) == 0 && parent != "/" && store.mode(parent) & UInt32(S_IFMT) != UInt32(S_IFDIR) {
                throw Failure("LLB: missing parent \(parent)")
            }
            if kinds[0] == 6 {
                var dir = ""
                for component in Self.cleanPath(path).split(separator: "/") {
                    dir += "/" + component
                    if store.mode(dir) & UInt32(S_IFMT) == UInt32(S_IFDIR) { continue }
                    guard store.mkdir(dir, mode: mode, uid: owner?.uid ?? -1, gid: owner?.gid ?? -1) == 0 else { throw Failure("LLB: mkdir \(dir)") }
                }
            } else {
                let tmp = scratch("mkfile")
                defer { unlink(tmp) }
                try (item.all(3).isEmpty ? Data() : item.one(3)).write(to: URL(fileURLWithPath: tmp))
                let fd = open(tmp, O_RDONLY | O_CLOEXEC)
                guard fd >= 0 else { throw Failure("LLB: cannot read temporary file") }
                defer { close(fd) }
                guard store.file(path, from: fd, mode: mode, uid: owner?.uid ?? 0, gid: owner?.gid ?? 0) == 0 else { throw Failure("LLB: mkfile \(path)") }
            }
        }
    }
}
