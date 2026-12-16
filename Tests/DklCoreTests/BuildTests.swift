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

}
