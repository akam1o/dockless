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

}
