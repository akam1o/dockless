import Foundation

extension Build {
    // RUN --mount=...: what is mounted where; target is absolute and clean (resolved against WORKDIR)
    struct Mount: Equatable {
        var type = "bind", target = "", source = "", from: String?, id = ""
        var sharing = "shared"
        var readonly = true
        var mode: mode_t?, uid: Int?, gid: Int?
        var required = false
        var env: String?  // a secret's variable
        var targetGiven = false
        var tmpfsSize = 0
    }
}

extension Build.Builder {
    typealias Mount = Build.Mount
    static func cleanPath(_ p: String, base: String = "/") -> String {
        var parts: [Substring] = []
        for c in ((p.hasPrefix("/") ? "" : base + "/") + p).split(separator: "/") {
            if c == "." { continue }
            if c == ".." {
                _ = parts.popLast()
                continue
            }
            parts.append(c)
        }
        return "/" + parts.joined(separator: "/")
    }

    // ---- ADD <url>
    static func isURL(_ s: String) -> Bool { s.hasPrefix("https://") || s.hasPrefix("http://") }
    static func isGitSource(_ s: String) -> Bool {
        if s.hasPrefix("git@") || s.hasPrefix("git://") || s.hasPrefix("ssh://") { return true }
        guard isURL(s), let u = URL(string: s) else { return false }
        return u.path.hasSuffix(".git") || u.path.contains(".git/")
    }
    // the name a download gets in a directory: the URL path's last component (BuildKit's rule)
    static func urlFileName(_ url: String) -> String {
        let base = (URL(string: url)?.path ?? "").split(separator: "/").last.map(String.init) ?? ""
        return base.isEmpty || base == "." ? "__unnamed__" : base
    }
    // where it goes: into dest when dest ends with / (or is a directory), else dest itself
    static func urlDest(_ url: String, dest: String, workdir: String, isDir: Bool = false) -> String {
        let abs = dest.hasPrefix("/") ? dest : "\(workdir)/\(dest)"
        return abs.hasSuffix("/") || isDir ? cleanPath("\(abs)/\(urlFileName(url))") : cleanPath(abs)
    }

    // ---- .dockerignore and --exclude patterns: moby's patternmatcher. A pattern matches a path or any of
    // its parents; the last pattern that matches decides; ! makes it an exception
    struct Pattern {
        var negate: Bool
        var re: NSRegularExpression
    }
    static func pattern(_ raw: String) -> Pattern? {
        var p = Substring(raw.trimmingCharacters(in: .whitespaces))
        let neg = p.hasPrefix("!")
        if neg { p = p.dropFirst().drop(while: { $0 == " " }) }
        var c = cleanPath(String(p))  // as filepath.Clean, rooted at the context
        c.removeFirst()
        if c.isEmpty { return nil }
        var re = "^"
        let ch = Array(c)
        var i = 0
        while i < ch.count {
            let x = ch[i]
            if x == "*" {
                if i + 1 < ch.count && ch[i + 1] == "*" {
                    i += 1
                    if i + 1 < ch.count && ch[i + 1] == "/" { i += 1 }
                    re += i + 1 >= ch.count ? ".*" : "(.*/)?"
                } else {
                    re += "[^/]*"
                }
            } else if x == "?" {
                re += "[^/]"
            } else if x == "\\" && i + 1 < ch.count {
                i += 1
                re += NSRegularExpression.escapedPattern(for: String(ch[i]))
            } else if x == "[" || x == "]" || x == "-" || x == "^" && i > 0 && ch[i - 1] == "[" {
                re.append(x)  // a character class passes through
            } else {
                re += NSRegularExpression.escapedPattern(for: String(x))
            }
            i += 1
        }
        guard let r = try? NSRegularExpression(pattern: re + "$") else { return nil }
        return Pattern(negate: neg, re: r)
    }
    static func matches(_ ps: [Pattern], _ rel: String) -> Bool {
        if ps.isEmpty || rel.isEmpty { return false }
        var paths = [rel]
        var r = Substring(rel)
        while let sl = r.lastIndex(of: "/") {
            r = r[..<sl]
            paths.append(String(r))
        }
        var out = false
        for p in ps where p.negate == out {  // (only a pattern that would change the answer is tried)
            let hit = paths.contains { p.re.firstMatch(in: $0, range: NSRange($0.startIndex..., in: $0)) != nil }
            if hit { out = !p.negate }
        }
        return out
    }

}
