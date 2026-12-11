// dockless build end to end on the stand-in engine (TestSupport.swift): RUN steps run on the Mac in the
// stage's root, so the Dockerfiles here keep to relative paths in what they run.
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
        return try Build.main(args)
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
