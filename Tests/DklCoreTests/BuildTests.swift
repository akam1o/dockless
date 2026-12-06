// Reading Dockerfiles: instructions, words, variables, exec form; and BuildKit's additions:
// heredocs, flags, RUN --mount, HEALTHCHECK, ONBUILD, ADD's URLs, ignore patterns, secrets.
import Testing

@testable import DklCore

@Suite struct DockerfileTests {
    init() { _ = TestEnv.home }  // the test store, before anything reads Store.home

    typealias B = Build.Builder

    @Test func continuationsJoinAndCommentsGo() {  // (a continued line loses its leading blanks)
        let text = "FROM a\n# comment\nRUN one \\\n  two\r\n\nCMD [\"x\"]\r\n"
        #expect(B.instructions(text) == ["FROM a", "RUN one  two", "CMD [\"x\"]"])
    }

    @Test func wordsHonourQuotes() {
        #expect(B.words("a \"b c\" 'd e' f\\ g") == ["a", "b c", "d e", "f g"])
    }

    @Test func variablesFromEnvThenArgs() {
        var st = Build.Stage()
        st.env["E"] = "env"
        st.args["A"] = "arg"
        st.args["E"] = "shadowed"
        #expect(B.expand(st, "$E ${A} ${MISSING:-def} \\$E") == "env arg def $E")
        #expect(B.expand(st, "${EMPTY_UNSET}x") == "x")
    }

    @Test func execFormOrNot() {
        #expect(B.execForm("[\"a\", \"b\"]") == ["a", "b"])
        #expect(B.execForm("echo hi") == nil)
        #expect(B.execForm("[1, 2]") == nil)
    }
}

@Suite struct BuildKitSyntaxTests {
    init() { _ = TestEnv.home }  // the test store, before anything reads Store.home

    typealias B = Build.Builder

    @Test func heredocBodiesFollowTheirLine() {
        let text = "FROM a\nRUN <<EOF\n# kept: a comment in a body\necho \\\nEOF\nRUN <<-EOT sh\n\techo tab\n\tEOT\nCMD x\n"
        let ins = B.parse(text)
        #expect(ins.map(\.text) == ["FROM a", "RUN <<EOF", "RUN <<-EOT sh", "CMD x"])
        #expect(ins[1].heredocs == [Build.Heredoc(name: "EOF", body: "# kept: a comment in a body\necho \\\n")])
        #expect(ins[2].heredocs[0].chomp && ins[2].heredocs[0].content == "echo tab\n")
    }

    @Test func severalHeredocsQuotedOrNot() {
        let ins = B.parse("COPY <<A <<\"B\" /dir/\na $X\nA\nb $X\nB\n")
        #expect(ins.count == 1)
        #expect(ins[0].heredocs.map(\.name) == ["A", "B"])
        #expect(ins[0].heredocs.map(\.expand) == [true, false])
        #expect(ins[0].heredocs.map(\.body) == ["a $X\n", "b $X\n"])
    }

    @Test func notAHeredoc() {
        #expect(B.heredocs(in: "RUN echo \"<<EOF\" <<<word x<<y").isEmpty)
        #expect(B.parse("RUN echo <<EOF\nEOF").count == 1)
        #expect(B.parse("ENV A=<<EOF\nB=1").count == 2)  // only RUN, COPY and ADD take heredocs
    }

    @Test func runWithHeredocs() throws {
        let st = Build.Stage()
        let one = B.parse("RUN <<EOF\necho hi\nEOF")[0]
        #expect(try B.runArgv(st, "<<EOF", one.heredocs).argv == ["/bin/sh", "-c", "echo hi\n"])
        let bang = B.parse("RUN <<EOF\n#!/usr/bin/env python3\nprint(1)\nEOF")[0]
        let r = try B.runArgv(st, "<<EOF", bang.heredocs)
        #expect(r.argv == ["/dev/pipes/EOF"] && r.script?.name == "EOF")
        let stdin = B.parse("RUN python3 <<EOF\nprint(1)\nEOF")[0]
        #expect(try B.runArgv(st, "python3 <<EOF", stdin.heredocs).argv == ["/bin/sh", "-c", "python3 <<EOF\nprint(1)\nEOF"])
        #expect(throws: (any Error).self) { try B.runArgv(st, "[\"cat\"]", stdin.heredocs) }
    }

    @Test func flagsComeOffTheFront() {
        let (f, rest) = B.splitFlags("--mount=type=cache,target=\"/a b\" --network=none  echo --not-a-flag")
        #expect(f == ["--mount=type=cache,target=/a b", "--network=none"])
        #expect(rest == "echo --not-a-flag")
        #expect(B.splitFlags("<<EOF").flags.isEmpty)
    }

    @Test func mountSpecs() throws {
        let c = try B.parseMount("type=cache,target=/root/.cache/pip", workdir: "/app")
        #expect(c.id == "/root/.cache/pip" && !c.readonly && c.sharing == "shared")
        let b = try B.parseMount("source=package.json,target=package.json", workdir: "/app")
        #expect(b.type == "bind" && b.readonly && b.target == "/app/package.json" && b.source == "package.json")
        let rw = try B.parseMount("type=bind,target=.,rw", workdir: "/src")
        #expect(!rw.readonly && rw.target == "/src")
        let s = try B.parseMount("type=secret,id=npmrc", workdir: "/")
        #expect(s.target == "/run/secrets/npmrc" && !s.targetGiven && s.readonly)
        let s2 = try B.parseMount("type=secret,target=/root/.npmrc,mode=0440,uid=1000,required", workdir: "/")
        #expect(s2.id == ".npmrc" && s2.mode == 0o440 && s2.uid == 1000 && s2.required)
        let l = try B.parseMount("type=cache,id=apk,target=/var/cache/apk,sharing=locked,from=base,source=/x", workdir: "/")
        #expect(l.id == "apk" && l.sharing == "locked" && l.from == "base")
        #expect(try B.parseMount("type=tmpfs,target=/tmp,size=64m", workdir: "/").type == "tmpfs")
        for bad in ["type=ssh", "type=cache", "type=bind,target=/", "type=cache,target=/x,sharing=odd", "type=bind,target=/x,bogus=1", "type=secret"] {
            #expect(throws: (any Error).self) { try B.parseMount(bad, workdir: "/") }
        }
    }

    @Test func paths() {
        #expect(B.cleanPath("a/./b/../c", base: "/w") == "/w/a/c")
        #expect(B.cleanPath("/../x") == "/x")
        #expect(B.cleanPath(".", base: "/") == "/")
    }

    @Test func healthchecks() throws {
        let h = try B.healthcheck("--interval=30s --timeout=1m30s --start-period=500ms --start-interval=2s --retries=3 CMD curl -f http://localhost/ || exit 1")
        #expect(h["Test"] as? [String] == ["CMD-SHELL", "curl -f http://localhost/ || exit 1"])
        #expect(h["Interval"] as? Int64 == 30_000_000_000 && h["Timeout"] as? Int64 == 90_000_000_000)
        #expect(h["StartPeriod"] as? Int64 == 500_000_000 && h["StartInterval"] as? Int64 == 2_000_000_000 && h["Retries"] as? Int == 3)
        let e = try B.healthcheck("CMD [\"/bin/check\", \"-q\"]")
        #expect(e["Test"] as? [String] == ["CMD", "/bin/check", "-q"] && e["Interval"] == nil)
        #expect(try B.healthcheck("NONE")["Test"] as? [String] == ["NONE"])
        for bad in ["--interval=10 CMD x", "--interval=10us CMD x", "--retries=-1 CMD x", "--bogus=1 CMD x", "CMD", "--interval=1s NONE", "RUN x"] {
            #expect(throws: (any Error).self) { try B.healthcheck(bad) }
        }
    }

    @Test func goDurations() {
        #expect(B.goDuration("1h30m") == 5_400_000_000_000)
        #expect(B.goDuration("1.5s") == 1_500_000_000)
        #expect(B.goDuration("0") == 0)
        #expect(B.goDuration("10") == nil)
        #expect(B.goDuration("s") == nil)
    }

    @Test func onbuildTriggers() throws {
        #expect(try B.onbuildTrigger(" RUN make ") == "RUN make")
        for bad in ["ONBUILD RUN x", "FROM alpine", "maintainer me", ""] {
            #expect(throws: (any Error).self) { try B.onbuildTrigger(bad) }
        }
    }

    @Test func urlDestinations() {
        #expect(B.urlFileName("https://example.com/dl/tool-1.2.tar.gz?sig=x") == "tool-1.2.tar.gz")
        #expect(B.urlFileName("https://example.com/") == "__unnamed__")
        #expect(B.urlDest("https://example.com/a/b.txt", dest: "/opt/", workdir: "/") == "/opt/b.txt")
        #expect(B.urlDest("https://example.com/a/b.txt", dest: "c.txt", workdir: "/w") == "/w/c.txt")
        #expect(B.urlDest("https://example.com/a/b.txt", dest: "/opt", workdir: "/", isDir: true) == "/opt/b.txt")
        #expect(B.isGitSource("https://github.com/moby/buildkit.git#v0.10.1") && B.isGitSource("git@github.com:a/b.git"))
        #expect(!B.isGitSource("https://example.com/file.tar.gz"))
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

    @Test func secrets() throws {
        #expect(try B.parseSecret("id=npm,src=/tmp/npmrc", environment: [:]) == ("npm", .file("/tmp/npmrc")))
        #expect(try B.parseSecret("id=tok,env=GH_TOKEN", environment: ["GH_TOKEN": "v"]) == ("tok", .value("v")))
        #expect(try B.parseSecret("id=GH_TOKEN", environment: ["GH_TOKEN": "v"]) == ("GH_TOKEN", .value("v")))
        #expect(throws: (any Error).self) { try B.parseSecret("id=x,env=MISSING_FOR_SURE", environment: [:]) }
        #expect(throws: (any Error).self) { try B.parseSecret("src=/x", environment: [:]) }
    }
}
