// The Docker Engine API's objects as `dockless serve` keeps them: containers (each run by a dockless engine
// process this one starts), execs, networks and volumes, kept under ~/.dockless/api so a restarted
// server still knows them. One lock guards them all; waits use its condition.
import Darwin
import Foundation

enum API {
    static let version = "1.52"  // what docker 29's clients speak; older ones ask for less
    static let minVersion = "1.24"
    static let serverVersion = "29.10.1"
    static var dir: String { "\(Store.home)/api" }
    // every API container shares one engine network directory; a container's /etc/hosts is its own
    // and names only the containers it shares a network with (dockless's networks are sets of names)
    static var netDir: String { "\(Store.home)/net/api" }
    static let gateway = "10.89.255.254"  // the Mac, as host.docker.internal

    static let lock = NSCondition()
    nonisolated(unsafe) static var containers: [String: Ctr] = [:]  // by id
    nonisolated(unsafe) static var execs: [String: Exec] = [:]
    nonisolated(unsafe) static var networks: [String: Network] = [:]  // by id
    nonisolated(unsafe) static var subscribers: [Subscriber] = []
    nonisolated(unsafe) static var clients = 0  // connections open (the server is idle at none)
    nonisolated(unsafe) static var lastClient = Date()

    static func now() -> String { iso(Date()) }
    static func iso(_ d: Date?) -> String {
        guard let d else { return "0001-01-01T00:00:00Z" }
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        return f.string(from: d)
    }
    static func newID() -> String {
        var b = [UInt8](repeating: 0, count: 32)
        arc4random_buf(&b, b.count)
        return Store.hex(b)
    }
    static func save(_ obj: Any, _ path: String) {
        Store.mkdirs((path as NSString).deletingLastPathComponent)
        if let d = try? JSONSerialization.data(withJSONObject: obj, options: [.withoutEscapingSlashes]) { try? d.write(to: URL(fileURLWithPath: path), options: .atomic) }
    }
    static func load(_ path: String) -> [String: Any]? {
        FileManager.default.contents(atPath: path).flatMap { try? JSONSerialization.jsonObject(with: $0) as? [String: Any] }
    }
}

// ---- events: what `docker events` and compose watch
final class Subscriber: @unchecked Sendable {
    let conn: Conn
    let filters: [String: [String]]
    init(_ conn: Conn, _ filters: [String: [String]]) {
        self.conn = conn
        self.filters = filters
    }
}
extension API {
    // lock held
    static func event(_ type: String, _ action: String, id: String, attrs: [String: String]) {
        let t = Date().timeIntervalSince1970
        let e: [String: Any] = [
            "Type": type, "Action": action, "Actor": ["ID": id, "Attributes": attrs], "scope": "local",
            "time": Int(t), "timeNano": Int64(t * 1e9), "status": action, "id": id, "from": attrs["image"] ?? "",
        ]
        subscribers.removeAll { s in
            if !matches(s.filters, type: type, action: action, id: id, attrs: attrs) { return false }
            return !s.conn.sendChunkJSON(e)
        }
    }
    static func matches(_ f: [String: [String]], type: String, action: String, id: String, attrs: [String: String]) -> Bool {
        if let ts = f["type"], !ts.contains(type) { return false }
        if let es = f["event"], !es.contains(where: { action == $0 || action.hasPrefix($0 + ":") }) { return false }
        for k in ["container", "network", "volume", "image"] {
            if let l = f[k], type == k, !l.contains(where: { id.hasPrefix($0) || attrs["name"] == $0 }) { return false }
        }
        if let ls = f["label"] {
            for l in ls {
                let kv = l.split(separator: "=", maxSplits: 1).map(String.init)
                if kv.count == 2 ? attrs[kv[0]] != kv[1] : attrs[kv[0]] == nil { return false }
            }
        }
        return true
    }
}

// ---- networks
final class Network: @unchecked Sendable {
    var id, name, driver: String
    var labels: [String: String]
    var created: String
    var options: [String: String] = [:]
    var `internal` = false, attachable = true
    init(id: String, name: String, driver: String = "bridge", labels: [String: String] = [:]) {
        self.id = id
        self.name = name
        self.driver = driver
        self.labels = labels
        self.created = API.now()
    }
    var record: [String: Any] {
        ["Id": id, "Name": name, "Driver": driver, "Labels": labels, "Created": created, "Options": options, "Internal": `internal`, "Attachable": attachable]
    }
    // lock held
    var inspect: [String: Any] {
        var r = record
        r["Scope"] = "local"
        r["EnableIPv6"] = false
        r["Ingress"] = false
        r["ConfigOnly"] = false
        r["ConfigFrom"] = ["Network": ""]
        r["IPAM"] = ["Driver": "default", "Options": [:] as [String: String], "Config": [["Subnet": "10.89.0.0/16", "Gateway": API.gateway]]]
        var cs: [String: Any] = [:]
        for c in API.containers.values where c.networks[name] != nil {
            cs[c.id] = ["Name": c.name, "EndpointID": c.networks[name]!.endpoint, "MacAddress": "", "IPv4Address": "\(c.ip)/16", "IPv6Address": ""]
        }
        r["Containers"] = cs
        return r
    }
}
extension API {
    static let builtinNetworks = ["bridge", "host", "none"]
    // lock held
    static func network(_ ref: String) -> Network? {
        if let n = networks[ref] { return n }
        if let n = networks.values.first(where: { $0.name == ref }) { return n }
        let m = networks.values.filter { $0.id.hasPrefix(ref) }
        return m.count == 1 ? m[0] : nil
    }
    static func saveNetworks() { save(networks.values.map { $0.record }, "\(dir)/networks.json") }
    static func loadNetworks() {
        for r in (FileManager.default.contents(atPath: "\(dir)/networks.json").flatMap { try? JSONSerialization.jsonObject(with: $0) as? [[String: Any]] }) ?? [] {
            guard let id = r["Id"] as? String, let name = r["Name"] as? String else { continue }
            let n = Network(id: id, name: name, driver: r["Driver"] as? String ?? "bridge", labels: r["Labels"] as? [String: String] ?? [:])
            n.created = r["Created"] as? String ?? n.created
            n.options = r["Options"] as? [String: String] ?? [:]
            n.internal = r["Internal"] as? Bool ?? false
            networks[id] = n
        }
        for b in builtinNetworks where network(b) == nil {
            let n = Network(id: Store.sha256(Data("dockless-\(b)".utf8)), name: b, driver: b == "bridge" ? "bridge" : b == "host" ? "host" : "null")
            networks[n.id] = n
        }
    }
}

// ---- containers
struct Endpoint {
    var aliases: [String] = []
    var endpoint = API.newID()
}

final class Ctr: @unchecked Sendable {
    let id: String
    var name: String
    var created: String
    var image: String  // as the client named it
    var imageID: String
    var config: [String: Any]  // Docker's Config, the image's filled in
    var hostConfig: [String: Any]
    var networks: [String: Endpoint] = [:]
    var ip = ""
    var ports: [(guest: Int, proto: String, host: Int)] = []
    var removing = false
    var pendingAttach = 0  // clients attached before the start: its monitor waits for them
    var watching = false  // the server follows its monitor's events
    var starting = false  // a start request is launching its monitor
    var startError: Error?  // the last start's failure, for the requests that waited on it
    var startEpoch = 0  // starts made: an attach counted for one is that one's
    var startFailures = 0  // starts that failed: an attach waiting for a start ends with one
    var lastExit: Int?  // the exit code its monitor's last "die" said (kept: an AutoRemove takes the state file)

    // what its monitor last wrote (MonitorState); a monitor gone while the container ran means the
    // container ended with it
    var ms: MonitorState {
        guard var m = MonitorState.read(statePath) else { return MonitorState() }
        if (m.state == "running" || m.state == "restarting") && (m.monitor <= 0 || kill(m.monitor, 0) != 0) {
            m.state = "exited"
            m.pid = 0
            m.paused = false
        }
        return m
    }
    var state: String { ms.state }
    var pid: pid_t { ms.pid }
    var exitCode: Int { ms.exitCode }
    var paused: Bool { ms.paused }
    var restartCount: Int { ms.restartCount }
    var startedAt: Date? { ms.startedAt > 0 ? Date(timeIntervalSince1970: ms.startedAt) : nil }
    var finishedAt: Date? { ms.finishedAt > 0 ? Date(timeIntervalSince1970: ms.finishedAt) : nil }
    // State.Health, as Docker shows it
    var health: [String: Any]? {
        ms.health.map { h in
            [
                "Status": h.status, "FailingStreak": h.failingStreak,
                "Log": h.log.map { ["Start": $0.start, "End": $0.end, "ExitCode": $0.exitCode, "Output": $0.output] as [String: Any] },
            ]
        }
    }
    var statePath: String { "\(cdir)/state.json" }
    var specPath: String { "\(cdir)/monitor.json" }
    var socket: String { API.socketPath(short) }

    var short: String { String(id.prefix(12)) }
    var cdir: String { Store.containerDir(short) }
    var rootfs: String { "\(cdir)/rootfs" }
    // its image's chain (nil: the image has no layers): rootfs is only what the container changed
    var lower: String? {
        let s = ((try? String(contentsOfFile: "\(cdir)/lower", encoding: .utf8)) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        return s.isEmpty ? nil : s
    }
    var log: String { "\(cdir)/api.log" }
    var tty: Bool { config["Tty"] as? Bool ?? false }
    var labels: [String: String] { config["Labels"] as? [String: String] ?? [:] }

    init(id: String, name: String, image: String, imageID: String, config: [String: Any], hostConfig: [String: Any]) {
        self.id = id
        self.name = name
        self.image = image
        self.imageID = imageID
        self.config = config
        self.hostConfig = hostConfig
        self.created = API.now()
    }

    var record: [String: Any] {
        [
            "Id": id, "Name": name, "Created": created, "Image": image, "ImageID": imageID, "Config": config, "HostConfig": hostConfig,
            "Networks": networks.mapValues { ["Aliases": $0.aliases, "EndpointID": $0.endpoint] }, "IP": ip,
            "Ports": ports.map { ["guest": $0.guest, "proto": $0.proto, "host": $0.host] },
        ]
    }
    func save() { API.save(record, "\(API.dir)/containers/\(id).json") }
    static func from(_ r: [String: Any]) -> Ctr? {
        guard let id = r["Id"] as? String, let name = r["Name"] as? String else { return nil }
        let c = Ctr(
            id: id, name: name, image: r["Image"] as? String ?? "", imageID: r["ImageID"] as? String ?? "", config: r["Config"] as? [String: Any] ?? [:],
            hostConfig: r["HostConfig"] as? [String: Any] ?? [:])
        for (n, e) in r["Networks"] as? [String: [String: Any]] ?? [:] {
            c.networks[n] = Endpoint(aliases: e["Aliases"] as? [String] ?? [], endpoint: e["EndpointID"] as? String ?? API.newID())
        }
        c.created = r["Created"] as? String ?? c.created
        c.ip = r["IP"] as? String ?? ""
        c.ports = (r["Ports"] as? [[String: Any]] ?? []).compactMap { p in
            guard let g = p["guest"] as? Int, let h = p["host"] as? Int else { return nil }
            return (g, p["proto"] as? String ?? "tcp", h)
        }
        return c
    }
    var attrs: [String: String] {
        var a = labels
        a["name"] = name
        a["image"] = image
        return a
    }
}

extension API {
    // lock held: a container by id, id prefix or name
    static func container(_ ref: String) -> Ctr? {
        // one AutoRemove took while no server watched: its record is gone
        for c in containers.values where !c.removing && !Store.exists("\(dir)/containers/\(c.id).json") {
            containers[c.id] = nil
            event("container", "destroy", id: c.id, attrs: c.attrs)
        }
        let r = ref.hasPrefix("/") ? String(ref.dropFirst()) : ref
        if let c = containers[r] { return c }
        if let c = containers.values.first(where: { $0.name == r }) { return c }
        let m = containers.values.filter { $0.id.hasPrefix(r) }
        return m.count == 1 ? m[0] : nil
    }
    static func mustContainer(_ ref: String) throws -> Ctr {
        guard let c = container(ref) else { throw APIError(404, "No such container: \(ref)") }
        return c
    }
    static func loadContainers() {
        let d = "\(dir)/containers"
        for f in (try? FileManager.default.contentsOfDirectory(atPath: d)) ?? [] where f.hasSuffix(".json") {
            // (0.1's containers, clones of an unpacked image, have no lower: not read)
            guard let r = load("\(d)/\(f)"), let c = Ctr.from(r), Store.isDir(c.rootfs), Store.exists("\(c.cdir)/lower") else { continue }
            containers[c.id] = c  // its monitor, if it runs, kept it going
            for m in (try? FileManager.default.contentsOfDirectory(atPath: c.cdir)) ?? [] where m.hasPrefix("exec-") && m.hasSuffix(".meta") {
                if let e = Exec.load("\(c.cdir)/\(m)") { execs[e.id] = e }  // its execs too, for inspect and pause
            }
        }
        // AutoRemove exit codes a day old are not waited for any more
        let ex = "\(dir)/exits"
        for f in (try? FileManager.default.contentsOfDirectory(atPath: ex)) ?? [] {
            if let a = try? FileManager.default.attributesOfItem(atPath: "\(ex)/\(f)"), let t = a[.modificationDate] as? Date, Date().timeIntervalSince(t) > 86400 {
                unlink("\(ex)/\(f)")
            }
        }
    }
    // what an AutoRemove container's monitor wrote as it ended (its state went with it)
    static func exitRecord(_ id: String) -> Int? {
        (try? String(contentsOfFile: "\(dir)/exits/\(id)", encoding: .utf8)).flatMap { Int($0.trimmingCharacters(in: .whitespacesAndNewlines)) }
    }

    // an address no container of the server has: 10.89.0.2 up
    static func allocateIP() -> String {
        let used = Set(containers.values.map { $0.ip })
        for a in 0..<255 {
            for b in 2..<255 where !used.contains("10.89.\(a).\(b)") { return "10.89.\(a).\(b)" }
        }
        return "10.89.254.254"
    }

    // lock held: each container's /etc/hosts, from the networks it is on (the default bridge names no
    // one, as Docker's does not)
    static func writeHosts(_ only: Set<String>? = nil) {
        Store.mkdirs(netDir)
        for c in containers.values where only == nil || only!.contains(c.id) {
            var lines = ["127.0.0.1\tlocalhost", "::1\tlocalhost ip6-localhost ip6-loopback"]
            let hostname = c.config["Hostname"] as? String ?? c.short
            lines.append("\(c.ip)\t\(hostname) \(c.short)")
            lines.append("\(gateway)\thost.docker.internal gateway.docker.internal")
            for (n, _) in c.networks where n != "bridge" {
                for o in containers.values where o.id != c.id && o.networks[n] != nil && !o.ip.isEmpty {
                    let names = [o.name] + (o.networks[n]?.aliases ?? []) + [o.short]
                    lines.append("\(o.ip)\t" + Array(NSOrderedSet(array: names)).map { "\($0)" }.joined(separator: " "))
                }
            }
            for e in c.hostConfig["ExtraHosts"] as? [String] ?? [] {
                // name:ip, name=ip (newer clients); host-gateway is the Mac
                guard let sep = e.firstIndex(where: { $0 == ":" || $0 == "=" }) else { continue }
                let host = String(e[..<sep])
                var ip = String(e[e.index(after: sep)...])
                if ip == "host-gateway" { ip = gateway }
                lines.append("\(ip)\t\(host)")
            }
            try? (lines.joined(separator: "\n") + "\n").write(toFile: "\(netDir)/hosts.\(c.short)", atomically: true, encoding: .utf8)
        }
    }
    // lock held: the hosts files of c and of whoever shares a network with it
    static func rewriteHostsAround(_ c: Ctr) {
        let nets = Set(c.networks.keys)
        writeHosts(Set(containers.values.filter { $0.id == c.id || !nets.isDisjoint(with: $0.networks.keys) }.map { $0.id }))
    }
}

// ---- execs
final class Exec: @unchecked Sendable {
    let id: String
    let ctr: String
    var cmd: [String]
    var env: [String]
    var user: String?, workdir: String?
    var tty: Bool, attachStdin: Bool, attachStdout: Bool, attachStderr: Bool
    var started = false
    var statePath = ""  // its monitor's (set when the exec is made)
    var ms: MonitorState? { statePath.isEmpty ? nil : MonitorState.read(statePath) }
    var running: Bool { ms.map { $0.state == "running" && $0.monitor > 0 && kill($0.monitor, 0) == 0 } ?? false }
    var exitCode: Int? { ms.flatMap { $0.state == "exited" ? $0.exitCode : nil } }
    var pid: pid_t { ms?.pid ?? 0 }
    var socket: String { API.socketPath("\(ctr.prefix(12))-\(id.prefix(12))") }
    // kept beside the container, so a later server knows it
    var record: [String: Any] {
        [
            "Id": id, "Ctr": ctr, "Cmd": cmd, "Env": env, "User": user ?? "", "WorkingDir": workdir ?? "", "Tty": tty, "AttachStdin": attachStdin,
            "AttachStdout": attachStdout, "AttachStderr": attachStderr, "Started": started, "State": statePath,
        ]
    }
    func save(_ path: String) { API.save(record, path) }
    static func load(_ path: String) -> Exec? {
        guard let r = API.load(path), let id = r["Id"] as? String, let ctr = r["Ctr"] as? String else { return nil }
        let e = Exec(id: id, ctr: ctr, body: r)
        e.started = r["Started"] as? Bool ?? false
        e.statePath = r["State"] as? String ?? ""
        return e
    }
    init(id: String, ctr: String, body: [String: Any]) {
        self.id = id
        self.ctr = ctr
        cmd = body["Cmd"] as? [String] ?? []
        env = body["Env"] as? [String] ?? []
        user = (body["User"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        workdir = (body["WorkingDir"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        tty = body["Tty"] as? Bool ?? false
        attachStdin = body["AttachStdin"] as? Bool ?? false
        attachStdout = body["AttachStdout"] as? Bool ?? false
        attachStderr = body["AttachStderr"] as? Bool ?? false
    }
}
