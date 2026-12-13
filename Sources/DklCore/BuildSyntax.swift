// dockless build: reading the parts of a Dockerfile that BuildKit added, without touching any file —
// heredocs, instruction flags, RUN --mount specs, HEALTHCHECK, ONBUILD, ADD's URLs, and the
// .dockerignore patterns (moby's patternmatcher, ** and ! included).
import Foundation

extension Build {
    // <<NAME after RUN, COPY or ADD: the lines up to NAME. expand: the name was not quoted (COPY expands
    // build variables in the body then); chomp: <<- (leading tabs go)
    struct Heredoc: Equatable {
        var name: String, body: String
        var expand = true, chomp = false
        var content: String { chomp ? Builder.chomped(body) : body }
    }
    struct Instr: Equatable {
        var text: String
        var heredocs: [Heredoc] = []
    }

    // RUN --mount=...: what is mounted where; target is absolute and clean (resolved against WORKDIR)
    struct Mount: Equatable {
        var type = "bind", target = "", source = "", from: String?, id = ""
        var sharing = "shared"
        var readonly = true
        var mode: mode_t?, uid: Int?, gid: Int?
        var required = false
        var env: String?  // a secret's variable
        var targetGiven = false
    }
}

extension Build.Builder {
    typealias Heredoc = Build.Heredoc
    typealias Instr = Build.Instr
    typealias Mount = Build.Mount

    // ---- instructions: continuation lines joined, comments dropped, heredoc bodies taken whole
    static func parse(_ text: String) -> [Instr] {
        var out: [Instr] = []
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline)  // (CRLF is one Character)
        var cur = ""
        var k = 0
        while k < lines.count {
            var s = Substring(lines[k]).drop(while: { $0 == " " || $0 == "\t" })
            k += 1
            if s.hasPrefix("#") { continue }
            let cont = s.hasSuffix("\\")
            if cont { s = s.dropLast() }
            cur += s
            if cont && k < lines.count {
                cur += " "
                continue
            }
            let t = String(cur.drop(while: { $0 == " " }))
            cur = ""
            if t.isEmpty { continue }
            var ins = Instr(text: t)
            let op = t.prefix(while: { $0 != " " && $0 != "\t" }).uppercased()
            if ["RUN", "COPY", "ADD"].contains(op) {
                for var d in heredocs(in: t) {  // each body follows the line, in order, up to its name alone on a line
                    while k < lines.count {
                        let l = String(lines[k])
                        k += 1
                        if (d.chomp ? String(l.drop(while: { $0 == "\t" })) : l) == d.name { break }
                        d.body += l + "\n"
                    }
                    ins.heredocs.append(d)
                }
            }
            out.append(ins)
        }
        return out
    }
    static func instructions(_ text: String) -> [String] { parse(text).map(\.text) }

    // the heredocs a line opens: words (quotes kept) like <<EOF, <<-EOF, <<"EOF", 2<<'EOF' (BuildKit's rule)
    static func heredocs(in line: String) -> [Heredoc] {
        var out: [Heredoc] = []
        for w in rawWords(line) {
            guard let d = heredocWord(w) else { continue }
            out.append(d)
        }
        return out
    }
    static func heredocWord(_ w: String) -> Heredoc? {
        var s = Substring(w).drop(while: { $0.isASCII && $0.isNumber })
        guard s.hasPrefix("<<") else { return nil }
        s = s.dropFirst(2)
        let chomp = s.hasPrefix("-")
        if chomp { s = s.dropFirst() }
        guard !s.isEmpty, !s.contains("<"), !s.contains(where: \.isWhitespace) else { return nil }
        let unq = words(String(s))
        guard unq.count == 1, !unq[0].isEmpty else { return nil }
        return Heredoc(name: unq[0], body: "", expand: !s.contains(where: { $0 == "\"" || $0 == "'" }), chomp: chomp)
    }
    static func chomped(_ s: String) -> String {
        s.split(separator: "\n", omittingEmptySubsequences: false).map { $0.drop(while: { $0 == "\t" }) }.joined(separator: "\n")
    }

    // whitespace-separated, quotes and backslashes kept as written
    static func rawWords(_ s: String) -> [String] {
        var out: [String] = []
        var w = ""
        var q: Character? = nil
        var esc = false
        for ch in s {
            if esc {
                w.append(ch)
                esc = false
                continue
            }
            if ch == "\\" && q != "'" {
                w.append(ch)
                esc = true
                continue
            }
            if let qq = q {
                if ch == qq { q = nil }
                w.append(ch)
                continue
            }
            if ch == "\"" || ch == "'" {
                q = ch
                w.append(ch)
                continue
            }
            if ch == " " || ch == "\t" {
                if !w.isEmpty { out.append(w) }
                w = ""
                continue
            }
            w.append(ch)
        }
        if !w.isEmpty { out.append(w) }
        return out
    }

    // leading --flag[=value] words (quotes and backslashes resolved, as BuildKit does), and the rest as written
    static func splitFlags(_ s: String) -> (flags: [String], rest: String) {
        var flags: [String] = []
        let c = Array(s)
        var i = 0
        while true {
            while i < c.count && (c[i] == " " || c[i] == "\t") { i += 1 }
            guard i + 1 < c.count, c[i] == "-", c[i + 1] == "-" else { break }
            var w = ""
            var q: Character? = nil
            while i < c.count && (q != nil || (c[i] != " " && c[i] != "\t")) {
                if q == nil && (c[i] == "\"" || c[i] == "'") {
                    q = c[i]
                } else if let qq = q, c[i] == qq {
                    q = nil
                } else {
                    if c[i] == "\\" && i + 1 < c.count { i += 1 }
                    w.append(c[i])
                }
                i += 1
            }
            if w == "--" { break }
            flags.append(w)
        }
        return (flags, String(c[min(i, c.count)...]))
    }

    // "/a/./b/../c" -> "/a/c"; relative ones against base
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

    // ---- RUN --mount=type=...,key=value,... (CSV: a field may be quoted)
    static func csvFields(_ s: String) -> [String] {
        var out: [String] = []
        var f = ""
        var q = false
        for ch in s {
            if ch == "\"" {
                q.toggle()
            } else if ch == "," && !q {
                out.append(f)
                f = ""
            } else {
                f.append(ch)
            }
        }
        out.append(f)
        return out.filter { !$0.isEmpty }
    }

    static func parseMount(_ spec: String, workdir: String) throws -> Mount {
        var m = Mount()
        var ro: Bool?
        var target = ""
        func bool(_ v: String?, _ key: String) throws -> Bool {
            guard let v else { return true }
            switch v.lowercased() {
            case "true", "1": return true
            case "false", "0": return false
            default: throw Failure("--mount \(key)=\(v): true or false")
            }
        }
        for f in csvFields(spec) {
            let kv = f.split(separator: "=", maxSplits: 1).map(String.init)
            let key = kv[0].lowercased()
            let v = kv.count > 1 ? kv[1] : nil
            func val() throws -> String {
                guard let v else { throw Failure("--mount \(key) needs a value") }
                return v
            }
            switch key {
            case "type": m.type = try val()
            case "target", "dst", "destination", "dest": target = try val()
            case "source", "src": m.source = try val()
            case "from": m.from = try val()
            case "id": m.id = try val()
            case "sharing":
                m.sharing = try val()
                guard ["shared", "private", "locked"].contains(m.sharing) else { throw Failure("--mount sharing=\(m.sharing): shared, private or locked") }
            case "ro", "readonly": ro = try bool(v, key)
            case "rw", "readwrite": ro = try !bool(v, key)
            case "mode":
                guard let n = mode_t(try val(), radix: 8), n <= 0o7777 else { throw Failure("--mount mode=\(v ?? ""): an octal mode") }
                m.mode = n
            case "uid", "gid":
                guard let n = Int(try val()), UInt32(exactly: n) != nil else { throw Failure("--mount \(key)=\(v ?? ""): expected 0...4294967295") }
                if key == "uid" { m.uid = n } else { m.gid = n }
            case "required": m.required = try bool(v, key)
            case "env": m.env = try val()
            case "size": break  // tmpfs: a directory here, sized by the disk
            default: throw Failure("--mount: unknown option \(key)")
            }
        }
        switch m.type {
        case "bind": m.readonly = ro ?? true
        case "cache", "tmpfs": m.readonly = ro ?? false
        case "secret":
            m.readonly = true
            if m.id.isEmpty && !target.isEmpty { m.id = (target as NSString).lastPathComponent }
            guard !m.id.isEmpty else { throw Failure("--mount type=secret needs an id") }
            m.targetGiven = !target.isEmpty
            if target.isEmpty { target = "/run/secrets/\(m.id)" }
        case "ssh": throw Failure("RUN --mount=type=ssh is not supported (use a secret)")
        default: throw Failure("--mount type=\(m.type): bind, cache, tmpfs or secret")
        }
        guard !target.isEmpty else { throw Failure("--mount type=\(m.type) needs a target") }
        m.target = cleanPath(target, base: workdir.isEmpty ? "/" : workdir)
        guard m.target != "/" else { throw Failure("--mount target=/ would hide the whole root") }
        if m.type == "cache" && m.id.isEmpty { m.id = m.target }
        return m
    }

    // ---- HEALTHCHECK [--interval=D --timeout=D --start-period=D --start-interval=D --retries=N] CMD ... | NONE,
    // as Docker writes it in the config: durations in nanoseconds, zero ones left out
    static func healthcheck(_ text: String) throws -> [String: Any] {
        let (flags, rest) = splitFlags(text)
        var hc: [String: Any] = [:]
        for f in flags {
            let kv = f.dropFirst(2).split(separator: "=", maxSplits: 1).map(String.init)
            guard kv.count == 2 else { throw Failure("HEALTHCHECK \(f): --flag=value") }
            let names = ["interval": "Interval", "timeout": "Timeout", "start-period": "StartPeriod", "start-interval": "StartInterval"]
            if let field = names[kv[0]] {
                guard let ns = goDuration(kv[1]), ns >= 0 else { throw Failure("HEALTHCHECK --\(kv[0])=\(kv[1]): a duration such as 30s") }
                if ns > 0 && ns < 1_000_000 { throw Failure("HEALTHCHECK --\(kv[0]) cannot be less than 1ms") }
                if ns > 0 { hc[field] = ns }
            } else if kv[0] == "retries" {
                guard let n = Int(kv[1]), n >= 0 else { throw Failure("HEALTHCHECK --retries=\(kv[1]): a number") }
                if n > 0 { hc["Retries"] = n }
            } else {
                throw Failure("HEALTHCHECK: unknown flag --\(kv[0])")
            }
        }
        let r = rest.drop(while: { $0 == " " || $0 == "\t" })
        let word = r.prefix(while: { $0 != " " && $0 != "\t" }).uppercased()
        let cmd = String(r.dropFirst(word.count).drop(while: { $0 == " " || $0 == "\t" }))
        switch word {
        case "NONE":
            guard flags.isEmpty, cmd.isEmpty else { throw Failure("HEALTHCHECK NONE takes no flags or arguments") }
            return ["Test": ["NONE"]]
        case "CMD":
            guard !cmd.isEmpty else { throw Failure("HEALTHCHECK CMD needs a command") }
            hc["Test"] = execForm(cmd).map { ["CMD"] + $0 } ?? ["CMD-SHELL", cmd]
            return hc
        default: throw Failure("HEALTHCHECK: CMD or NONE")
        }
    }

    // Go's time.ParseDuration: "1h30m", "1.5s", "500ms", "0"; nanoseconds
    static func goDuration(_ s: String) -> Int64? {
        if s == "0" { return 0 }
        let units: [(String, Double)] = [("ns", 1), ("us", 1e3), ("µs", 1e3), ("ms", 1e6), ("s", 1e9), ("m", 60e9), ("h", 3600e9)]
        var rest = Substring(s)
        var total = 0.0
        guard !rest.isEmpty else { return nil }
        while !rest.isEmpty {
            let num = rest.prefix(while: { $0.isASCII && ($0.isNumber || $0 == ".") })
            guard !num.isEmpty, let v = Double(num) else { return nil }
            rest = rest.dropFirst(num.count)
            let u = rest.prefix(while: { !($0.isASCII && ($0.isNumber || $0 == ".")) })
            guard let f = units.first(where: { $0.0 == u })?.1 else { return nil }
            rest = rest.dropFirst(u.count)
            total += v * f
        }
        return total < 9.2e18 ? Int64(total) : nil
    }

    // ONBUILD INSTRUCTION ...: kept as written, run in the build that uses the image as its base
    static func onbuildTrigger(_ text: String) throws -> String {
        let t = text.trimmingCharacters(in: .whitespaces)
        let op = t.prefix(while: { $0 != " " && $0 != "\t" }).uppercased()
        guard !op.isEmpty else { throw Failure("ONBUILD needs an instruction") }
        if ["ONBUILD", "FROM", "MAINTAINER"].contains(op) { throw Failure("ONBUILD \(op) is not allowed") }
        return t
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

    // ---- --secret id=ID[,src=PATH | ,env=VAR] (type=file|env): what a RUN may mount, never in the image
    enum Secret: Equatable {
        case file(String)
        case value(String)
    }
    static func parseSecret(_ spec: String, environment: [String: String]) throws -> (String, Secret) {
        var id = ""
        var src: String?
        var env: String?
        var type: String?
        for f in csvFields(spec) {
            let kv = f.split(separator: "=", maxSplits: 1).map(String.init)
            guard kv.count == 2 else { throw Failure("--secret \(spec): id=ID,src=PATH or id=ID,env=VAR") }
            switch kv[0] {
            case "id": id = kv[1]
            case "src", "source": src = kv[1]
            case "env": env = kv[1]
            case "type": type = kv[1]
            default: throw Failure("--secret: unknown key \(kv[0])")
            }
        }
        guard !id.isEmpty else { throw Failure("--secret \(spec): needs id=") }
        if let src, type != "env" { return (id, .file((src as NSString).expandingTildeInPath)) }
        let name = env ?? src ?? id
        if let v = environment[name] { return (id, .value(v)) }
        if type != "env", env == nil, Store.exists(id) { return (id, .file(id)) }  // (buildx: a bare id may name a file)
        throw Failure("--secret \(id): no file given and no \(name) in the environment")
    }
}
