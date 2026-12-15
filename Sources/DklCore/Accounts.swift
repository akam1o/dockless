import DocklessKit

extension Run {
    // One resolution of a process identity or COPY owner. Files can change between steps.
    final class Accounts {
        let root: String
        let lower: String?
        init(_ root: String, lower: String?) {
            self.root = root
            self.lower = lower
        }
        private func rows(_ path: String) -> [[String]] {
            Run.rootFile(root, lower: lower, path).split(separator: "\n").map {
                $0.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
            }
        }
        private lazy var passwd = rows("/etc/passwd")
        private lazy var groups = rows("/etc/group")

        func ids(_ name: String) -> (Int, Int)? {
            guard let f = passwd.first(where: { $0.count > 3 && $0[0] == name }) else { return nil }
            return (Int(f[2]) ?? 0, Int(f[3]) ?? 0)
        }

        func groupID(_ name: String) -> Int? {
            guard let f = groups.first(where: { $0.count > 2 && $0[0] == name }) else { return nil }
            return Int(f[2]) ?? 0
        }

        // "name", "uid", "name:group" or "uid:gid" against the container's /etc/passwd and /etc/group. A name neither
        // has is an error, as runc's (never root in its place); a uid it has not, that uid with gid 0
        func lookupUser(_ spec: String) throws -> (uid: Int, gid: Int, home: String?) {
            let parts = spec.split(separator: ":", maxSplits: 1).map(String.init)
            let user = parts.first ?? ""
            let group = parts.count > 1 ? parts[1] : ""
            var uid = 0
            var gid = 0
            var home: String?
            var found = false
            let n = Int(user)  // (a number is a uid, matched by uid only; a name by name, as Docker's runc reads them)
            for f in passwd {
                guard f.count > 2 else { continue }
                if n.map({ Int(f[2]) == $0 }) ?? (f[0] == user) {
                    uid = Int(f[2]) ?? 0
                    gid = f.count > 3 ? Int(f[3]) ?? 0 : 0
                    if f.count > 5 { home = f[5] }
                    found = true
                    break
                }
            }
            if !found, let n { uid = n }
            if !found && n == nil { throw Failure("unable to find user \(user): no matching entries in passwd file") }
            if !group.isEmpty {
                if let n = Int(group) {
                    gid = n
                } else {
                    guard let id = groupID(group) else { throw Failure("unable to find group \(group): no matching entries in group file") }
                    gid = id
                }
            }
            return (uid, gid, home)
        }
        // The supplementary groups Docker gives a process run as spec (lookupUser's) whose gid is gid: that gid;
        // unless spec names a group, each group of /etc/group that lists the user's name (from /etc/passwd); then
        // extra's (--group-add: a gid, or a group's name; one none has an error, as runc's). The engine sorts them, as
        // Linux's setgroups does. (A number is a uid, its passwd line found by uid, as lookupUser's.)
        func userGroups(_ spec: String, gid: Int, extra: [String] = []) throws -> [Int] {
            let parts = spec.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: false).map(String.init)
            var name: String?
            let n = Int(parts[0])
            for f in passwd {
                if f.count > 2 && (n.map { Int(f[2]) == $0 } ?? (f[0] == parts[0])) {
                    name = f[0]
                    break
                }
            }
            var out = [gid]
            if parts.count == 1, let name {
                for f in groups where f.count > 3 && f[3].split(separator: ",").contains(Substring(name)) { out.append(Int(f[2]) ?? 0) }
            }
            for g in extra {
                if let n = Int(g) {
                    out.append(n)
                } else if let f = groups.first(where: { $0.count > 2 && $0[0] == g }) {
                    out.append(Int(f[2]) ?? 0)
                } else {
                    throw Failure("unable to find group \(g): no matching entries in group file")
                }
            }
            return out
        }
    }
}
