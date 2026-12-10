// dockless serve: the Docker Engine API on a unix socket, spoken to as Docker's clients do (a store of its
// own under .test-data; alpine pulled once, network access the first time).
import Darwin
import Foundation
import Testing

@Suite(.serialized) struct ApiTests {
    static let home = "\(Fixture.data)/api-home"
    static let sock = "/tmp/dockless-api-test-\(getpid()).sock"  // short: a unix socket's path is capped at 104 bytes, a checkout's is not

    // one request on a connection of its own: the status and the body (chunks joined)
    static func call(_ method: String, _ path: String, _ body: Any? = nil) throws -> (status: Int, body: Data) {
        let fd = try connect()
        defer { close(fd) }
        let b = try body.map { try JSONSerialization.data(withJSONObject: $0) } ?? Data()
        send(fd, "\(method) /v1.52\(path) HTTP/1.1\r\nHost: d\r\nContent-Type: application/json\r\nContent-Length: \(b.count)\r\n\r\n", b)
        shutdown(fd, SHUT_WR)  // the server ends the connection after this request
        let raw = readAll(fd)
        guard let end = raw.range(of: Data("\r\n\r\n".utf8)) else { throw Fixture.Failure("no response") }
        let head = String(decoding: raw[..<end.lowerBound], as: UTF8.self)
        let status = Int(head.split(separator: " ")[1]) ?? 0
        var rest = Data(raw[end.upperBound...])
        if head.lowercased().contains("transfer-encoding: chunked") {
            var out = Data()
            while let nl = rest.range(of: Data("\r\n".utf8)), let n = Int(String(decoding: rest[..<nl.lowerBound], as: UTF8.self), radix: 16), n > 0 {
                out += rest[nl.upperBound..<(nl.upperBound + n)]
                rest = Data(rest[(nl.upperBound + n + 2)...])
            }
            rest = out
        }
        return (status, rest)
    }
    static func json(_ method: String, _ path: String, _ body: Any? = nil) throws -> [String: Any] {
        let r = try call(method, path, body)
        return (try? JSONSerialization.jsonObject(with: r.body)) as? [String: Any] ?? [:]
    }
    // a hijacked stream (exec start): stdin sent, then the frames until the server ends it
    static func hijack(_ path: String, _ body: Any, stdin: String) throws -> [(UInt8, String)] {
        let fd = try connect()
        defer { close(fd) }
        let b = try JSONSerialization.data(withJSONObject: body)
        send(fd, "POST /v1.52\(path) HTTP/1.1\r\nHost: d\r\nContent-Type: application/json\r\nConnection: Upgrade\r\nUpgrade: tcp\r\nContent-Length: \(b.count)\r\n\r\n", b)
        var head = Data()
        var c: UInt8 = 0
        while !head.suffix(4).elementsEqual(Data("\r\n\r\n".utf8)) && read(fd, &c, 1) == 1 { head.append(c) }
        send(fd, stdin, Data())
        shutdown(fd, SHUT_WR)
        let d = [UInt8](readAll(fd))
        var out: [(UInt8, String)] = []
        var i = 0
        while i + 8 <= d.count {
            let n = Int(d[(i + 4)..<(i + 8)].reduce(UInt32(0)) { $0 << 8 | UInt32($1) })
            out.append((d[i], String(decoding: d[(i + 8)..<min(d.count, i + 8 + n)], as: UTF8.self)))
            i += 8 + n
        }
        return out
    }
    static func connect() throws -> Int32 {
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        var a = sockaddr_un()
        a.sun_family = sa_family_t(AF_UNIX)
        withUnsafeMutableBytes(of: &a.sun_path) { b in for (i, ch) in sock.utf8.enumerated() { b[i] = ch } }
        let r = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) } }
        if r != 0 {
            close(fd)
            throw Fixture.Failure("connect \(sock): \(errno)")
        }
        return fd
    }
    static func send(_ fd: Int32, _ s: String, _ d: Data) {
        let all = Data(s.utf8) + d
        _ = all.withUnsafeBytes { write(fd, $0.baseAddress!, $0.count) }
    }
    static func readAll(_ fd: Int32) -> Data {
        var out = Data()
        var buf = [UInt8](repeating: 0, count: 65536)
        while true {
            let n = read(fd, &buf, buf.count)
            if n <= 0 { break }
            out += buf[0..<n]
        }
        return out
    }
    static func words(_ d: Data) -> String { Fixture.words(String(decoding: d, as: UTF8.self)) }
    // a log's frames as text, stdout and stderr together
    static func text(_ d: Data) -> String {
        let b = [UInt8](d)
        var out = ""
        var i = 0
        while i + 8 <= b.count {
            let n = Int(b[(i + 4)..<(i + 8)].reduce(UInt32(0)) { $0 << 8 | UInt32($1) })
            out += String(decoding: b[(i + 8)..<min(b.count, i + 8 + n)], as: UTF8.self)
            i += 8 + n
        }
        return out
    }

    // a server on the test store, up until the returned process is ended
    static func startServer() throws -> Process {
        try Fixture.ready.get()
        try FileManager.default.createDirectory(atPath: home, withIntermediateDirectories: true)
        let server = Process()
        server.executableURL = URL(fileURLWithPath: Fixture.binary)
        server.arguments = ["serve", "--socket", sock]
        server.environment = ProcessInfo.processInfo.environment.merging(["DOCKLESS_HOME": home]) { $1 }
        server.standardError = FileHandle.nullDevice
        try server.run()
        for _ in 0..<50 where (try? connect()).map({ close($0) }) == nil { usleep(100_000) }
        return server
    }

    @Test func containersNetworksExecAndStop() throws {
        let server = try Self.startServer()
        defer {
            for n in ["web", "client"] { _ = try? Self.call("DELETE", "/containers/\(n)?force=1") }
            _ = try? Self.call("DELETE", "/networks/app")
            server.terminate()
            server.waitUntilExit()
        }

        #expect(String(decoding: try Self.call("GET", "/_ping").body, as: UTF8.self) == "OK")
        #expect(try Self.json("GET", "/version")["ApiVersion"] as? String == "1.52")
        let pull = try Self.call("POST", "/images/create?fromImage=alpine&tag=3.22")
        #expect(String(decoding: pull.body, as: UTF8.self).contains("Downloaded newer image for alpine:3.22"))

        #expect(try Self.call("POST", "/networks/create", ["Name": "app"]).status == 201)
        let web: [String: Any] = [
            "Image": "alpine:3.22", "ExposedPorts": ["8080/tcp": [String: Any]()],
            "Cmd": ["sh", "-c", "trap 'echo bye; exit 0' TERM; while :; do echo hello-web | nc -l -p 8080; done & wait"],
            "HostConfig": ["NetworkMode": "app", "PortBindings": ["8080/tcp": [["HostPort": ""]]]],
            "NetworkingConfig": ["EndpointsConfig": ["app": ["Aliases": ["webby"]]]],
        ]
        #expect(try Self.call("POST", "/containers/create?name=web", web).status == 201)
        #expect(try Self.call("POST", "/containers/web/start").status == 204)
        let inspect = try Self.json("GET", "/containers/web/json")
        let id = inspect["Id"] as? String ?? ""
        #expect((inspect["State"] as? [String: Any])?["Running"] as? Bool == true)
        let ports = ((inspect["NetworkSettings"] as? [String: Any])?["Ports"] as? [String: Any])?["8080/tcp"] as? [[String: String]]
        let port = Int(ports?.first?["HostPort"] ?? "") ?? 0
        #expect(port > 0)
        for _ in 0..<50 where Fixture.run("/usr/bin/nc", ["-z", "127.0.0.1", "\(port)"], timeout: 5).status != 0 { usleep(100_000) }  // listening

        // by name and by alias from a container on the network; the published port from the Mac (the
        // server's nc takes one connection at a time: the client tries again)
        let client: [String: Any] = [
            "Image": "alpine:3.22",
            "Cmd": ["sh", "-c", "hostname; for h in webby web; do for i in 1 2 3 4 5 6 7 8 9 10; do nc $h 8080 </dev/null && break; sleep 0.2; done; done"],
            "HostConfig": ["NetworkMode": "app"],
        ]
        let cid = try Self.json("POST", "/containers/create?name=client", client)["Id"] as? String ?? ""
        #expect(try Self.call("POST", "/containers/client/start").status == 204)
        #expect(try Self.json("POST", "/containers/client/wait")["StatusCode"] as? Int == 0)
        #expect(Fixture.words(Self.text(try Self.call("GET", "/containers/client/logs?stdout=1&stderr=1").body)) == "\(cid.prefix(12)) hello-web hello-web")
        let fromMac = Fixture.run("/usr/bin/nc", ["127.0.0.1", "\(port)"], timeout: 10)
        #expect(Fixture.words(fromMac.stdout) == "hello-web")

        // exec: stdin in, stdout and stderr apart, the exit code
        let eid =
            try Self.json("POST", "/containers/web/exec", ["Cmd": ["sh", "-c", "cat; echo oops >&2; exit 5"], "AttachStdin": true, "AttachStdout": true, "AttachStderr": true])[
                "Id"] as? String ?? ""
        let frames = try Self.hijack("/exec/\(eid)/start", ["Detach": false, "Tty": false], stdin: "piped\n")
        #expect(frames.filter { $0.0 == 1 }.map { $0.1 }.joined() == "piped\n")
        #expect(frames.filter { $0.0 == 2 }.map { $0.1 }.joined() == "oops\n")
        #expect(try Self.json("GET", "/exec/\(eid)/json")["ExitCode"] as? Int == 5)

        // stop: SIGTERM reaches the guest, which ends on its own
        #expect(try Self.call("POST", "/containers/web/stop?t=10").status == 204)
        #expect(Self.text(try Self.call("GET", "/containers/web/logs?stdout=1&tail=1").body) == "bye\n")
        let list = try JSONSerialization.jsonObject(with: try Self.call("GET", "/containers/json?all=1").body) as? [[String: Any]] ?? []
        #expect(Set(list.compactMap { $0["Id"] as? String }) == [id, cid])
        #expect(try Self.call("DELETE", "/containers/web").status == 204)
        #expect(try Self.call("GET", "/containers/web/json").status == 404)
    }

    // any Linux signal reaches the guest (real-time ones too); pause freezes it; stats count it
    // a client slower than the container's output (an attach, then logs) gets all of it, as Docker's does:
    // the output waits for it (it was dropped once 8 MB waited, the stream cut short)
    @Test func slowClientsGetAllTheOutput() throws {
        let server = try Self.startServer()
        defer {
            _ = try? Self.call("DELETE", "/containers/big?force=1")
            Self.stopServer(server)
        }
        _ = try? Self.call("DELETE", "/containers/big?force=1")  // (one a run cut short left)
        try Self.alpine()
        let size = 20_000_000  // (the 8 MB that waited for a client, well past)
        #expect(try Self.call("POST", "/containers/create?name=big", ["Image": "alpine:3.22", "Cmd": ["sh", "-c", "yes 0123456789abcdef | head -c \(size)"]]).status == 201)
        let (a, head) = try Self.attach("big", "stream=1&stdout=1&stderr=1")
        #expect(try Self.call("POST", "/containers/big/start").status == 204)
        sleep(2)
        let attached = Self.payload(head + Self.readAll(a), chunked: false)
        close(a)
        #expect(attached == size)
        let l = try Self.connect()
        Self.send(l, "GET /v1.52/containers/big/logs?stdout=1&stderr=1 HTTP/1.1\r\nHost: d\r\n\r\n", Data())
        shutdown(l, SHUT_WR)
        sleep(2)
        let logged = Self.payload(Self.readAll(l), chunked: true)
        close(l)
        #expect(logged == size)
    }

    @Test func signalsPauseAndStats() throws {
        let server = try Self.startServer()
        defer {
            _ = try? Self.call("DELETE", "/containers/sig?force=1")
            server.terminate()
            server.waitUntilExit()
        }
        _ = try Self.call("POST", "/images/create?fromImage=alpine&tag=3.22")
        let body: [String: Any] = [
            "Image": "alpine:3.22", "Cmd": ["sh", "-c", "trap 'echo usr2' USR2; trap 'echo rt40' 40; i=0; while :; do i=$((i+1)); echo $i > /n; sleep 0.05; done"],
        ]
        #expect(try Self.call("POST", "/containers/create?name=sig", body).status == 201)
        #expect(try Self.call("POST", "/containers/sig/start").status == 204)
        func logs() throws -> String { Self.text(try Self.call("GET", "/containers/sig/logs?stdout=1").body) }
        func wait(_ cond: () throws -> Bool) rethrows -> Bool {  // (up to 5 s; asked no more once it holds)
            for _ in 0..<100 {
                if try cond() { return true }
                usleep(50_000)
            }
            return try cond()
        }
        func counter() throws -> Int {
            let r = try Self.call("GET", "/containers/sig/archive?path=/n")
            let tar = "\(Fixture.data)/n.tar"
            try r.body.write(to: URL(fileURLWithPath: tar))
            return Int(Fixture.words(Fixture.run("/usr/bin/tar", ["-xOf", tar, "n"]).stdout)) ?? -1
        }
        // (the loop counting: its traps set, however long the start took under load; a USR2 before would end it)
        #expect(try wait { try counter() > 0 })
        #expect(try Self.call("POST", "/containers/sig/kill?signal=SIGUSR2").status == 204)
        #expect(try wait { try logs() == "usr2\n" })
        #expect(try Self.call("POST", "/containers/sig/kill?signal=SIGRTMIN%2B6").status == 204)
        #expect(try wait { try logs() == "usr2\nrt40\n" })
        // paused: the counter stands still; unpaused: it goes on
        #expect(try Self.call("POST", "/containers/sig/pause").status == 204)
        #expect(try Self.json("GET", "/containers/sig/json")["State"].map { ($0 as? [String: Any])?["Paused"] as? Bool } == true)
        let a = try counter()
        usleep(500_000)
        #expect(try counter() == a)
        #expect(try Self.call("POST", "/containers/sig/unpause").status == 204)
        let goes = try wait { try counter() > a }
        let state = goes ? "" : "\(try counter()) \(try Self.json("GET", "/containers/sig/json")["State"] ?? "") \(try logs())"
        #expect(goes, "paused at \(a), then \(state)")
        let st = try Self.json("GET", "/containers/sig/stats?stream=false&one-shot=true")
        #expect(((st["cpu_stats"] as? [String: Any])?["cpu_usage"] as? [String: Any])?["total_usage"] as? Int ?? 0 > 0)
        #expect((st["memory_stats"] as? [String: Any])?["usage"] as? Int ?? 0 > 1 << 20)
    }

    // a container's monitor keeps it going without a server; the next server finds it as it is
    @Test func containersOutliveTheServer() throws {
        var server = try Self.startServer()
        defer {
            _ = try? Self.call("DELETE", "/containers/tick?force=1")
            server.terminate()
            server.waitUntilExit()
        }
        _ = try Self.call("POST", "/images/create?fromImage=alpine&tag=3.22")
        let body: [String: Any] = ["Image": "alpine:3.22", "Cmd": ["sh", "-c", "i=0; while :; do i=$((i+1)); echo $i; sleep 0.1; done"]]
        #expect(try Self.call("POST", "/containers/create?name=tick", body).status == 201)
        #expect(try Self.call("POST", "/containers/tick/start").status == 204)
        usleep(500_000)
        server.terminate()
        server.waitUntilExit()
        func last() throws -> Int { Int(Self.text(try Self.call("GET", "/containers/tick/logs?stdout=1&tail=1").body).trimmingCharacters(in: .whitespacesAndNewlines)) ?? -1 }
        usleep(1_000_000)  // no server: the log grows on
        server = try Self.startServer()
        let state = try Self.json("GET", "/containers/tick/json")["State"] as? [String: Any]
        #expect(state?["Running"] as? Bool == true)
        let n = try last()
        #expect(n >= 12)  // it counted on while no server ran
        let e = try Self.json("POST", "/containers/tick/exec", ["Cmd": ["echo", "exec-ok"], "AttachStdout": true])["Id"] as? String ?? ""
        #expect(try Self.hijack("/exec/\(e)/start", ["Detach": false], stdin: "").map { $0.1 }.joined() == "exec-ok\n")
        #expect(try Self.call("POST", "/containers/tick/stop?t=2").status == 204)
        #expect((try Self.json("GET", "/containers/tick/json")["State"] as? [String: Any])?["Running"] as? Bool == false)
    }

    // Docker's own CLI and compose plugin (fetched once into .test-data/tools, checksums pinned)
    @Test func dockerCLIAndCompose() throws {
        let tools = "\(Fixture.data)/tools"
        try Fixture.check(Fixture.run("/bin/sh", ["\(Fixture.repo)/scripts/fetch-docker-tools.sh", tools]), "fetching the docker CLI")
        let server = try Self.startServer()
        defer {
            server.terminate()
            server.waitUntilExit()
        }
        let project = "\(Fixture.data)/api-project"
        try? FileManager.default.removeItem(atPath: project)
        try FileManager.default.createDirectory(atPath: project, withIntermediateDirectories: true)
        try """
        services:
          web:
            image: alpine:3.22
            command: sh -c 'while :; do echo hello-web | nc -l -p 8080; done'
            healthcheck: {test: ["CMD-SHELL", "nc -z localhost 8080"], interval: 1s, retries: 30}
          client:
            image: alpine:3.22
            depends_on: {web: {condition: service_healthy}}
            command: sh -c 'for i in 1 2 3 4 5 6 7 8 9 10; do nc web 8080 </dev/null && break; sleep 0.2; done'
        """.write(toFile: "\(project)/compose.yaml", atomically: true, encoding: .utf8)
        // the CLI and the plugin: DOCKER_HOST to the server, DOCKER_CONFIG to where the plugin is
        func docker(_ args: [String], timeout: TimeInterval = 120) -> Fixture.Output {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/env")
            p.arguments = ["DOCKER_HOST=unix://\(Self.sock)", "DOCKER_CONFIG=\(tools)/config", "\(tools)/docker"] + args
            p.currentDirectoryURL = URL(fileURLWithPath: project)
            let out = Pipe()
            p.standardOutput = out
            p.standardError = out
            p.standardInput = FileHandle.nullDevice
            guard (try? p.run()) != nil else { return Fixture.Output(stdout: "", stderr: "", status: -1) }
            let d = out.fileHandleForReading.readDataToEndOfFile()
            p.waitUntilExit()
            return Fixture.Output(stdout: String(decoding: d, as: UTF8.self), stderr: "", status: p.terminationStatus)
        }
        let run = docker(["run", "--rm", "alpine:3.22", "sh", "-c", "echo from-cli; exit 3"])
        #expect(run.stdout.contains("from-cli") && run.status == 3)
        // the engine's path-cache generation (POSIX shared memory named after the root: sys/path.c) goes with the
        // container: docker rm's, or --rm's when it ends
        func pathCache(_ cidfile: String) -> String {
            let id = ((try? String(contentsOfFile: cidfile, encoding: .utf8)) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            var h: UInt64 = 1_469_598_103_934_665_603
            for b in "\(Self.home)/c/\(id.prefix(12))/rootfs".utf8 { h = (h ^ UInt64(b)) &* 1_099_511_628_211 }
            return String(format: "/dkl.%016llx", h)
        }
        let kept = "\(project)/kept.cid"
        let removed = "\(project)/removed.cid"
        unlink(kept)
        unlink(removed)
        #expect(docker(["run", "--cidfile", kept, "--name", "shm-kept", "alpine:3.22", "true"]).status == 0)
        #expect(shm_unlink(pathCache(kept)) == 0)  // (there while the container is: the check's own control)
        #expect(docker(["rm", "shm-kept"]).status == 0)
        #expect(docker(["run", "--rm", "--cidfile", removed, "alpine:3.22", "true"]).status == 0)
        // (its monitor removes it after docker run has its exit code: its directory, gone last)
        let rid = ((try? String(contentsOfFile: removed, encoding: .utf8)) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        for _ in 0..<100 where FileManager.default.fileExists(atPath: "\(Self.home)/c/\(rid.prefix(12))") { usleep(50_000) }
        #expect(shm_unlink(pathCache(removed)) != 0 && errno == ENOENT)
        let up = docker(["compose", "up", "-d"])  // the client starts once web is healthy
        #expect(up.status == 0, "\(up.stdout)")
        let ps = docker(["compose", "ps", "--format", "{{.Service}} {{.Status}}"])
        #expect(ps.stdout.contains("web Up") && ps.stdout.contains("(healthy)"), "\(ps.stdout)")
        let wait = docker(["compose", "wait", "client"])
        #expect(wait.status == 0 && wait.stdout.contains("exited with status code 0"), "\(wait.stdout)")
        #expect(docker(["compose", "logs", "--no-log-prefix", "client"]).stdout.contains("hello-web"))
        #expect(docker(["compose", "down"]).status == 0)
        #expect(Fixture.words(docker(["ps", "-aq", "--filter", "label=com.docker.compose.project=api-project"]).stdout).isEmpty)
    }
}
