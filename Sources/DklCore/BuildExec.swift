import Darwin
import DocklessKit
import Foundation

extension Build.Builder {
    // ---- RUN: dockless run [--ids ...] [-v HOST:GUEST[:ro]]... ROOT ARGV... in the stage's working directory
    func run(_ st: Stage, _ argv: [String], volumes: [String] = [], hosts: [String] = [], limits: [[String: Any]] = [], env extra: [String] = [], step: BuildStep? = nil) throws {
        var a = ["run", "--path-cache", "1"]  // a stage's root is dockless's own
        let network = sdir + "/net-" + UUID().uuidString
        defer { if !hosts.isEmpty { Store.rmrf(network) } }
        if !hosts.isEmpty {
            try FileManager.default.createDirectory(atPath: network, withIntermediateDirectories: false)
            let lines = ["127.0.0.1 localhost", "::1 localhost ip6-localhost"] + hosts
            try (lines.joined(separator: "\n") + "\n").write(toFile: network + "/hosts", atomically: true, encoding: .utf8)
            a += ["--net", network, "--ip", "10.89.0.2"]
        }
        if st.arch == "amd64" {
            guard let runner = Store.amd64Runner else { throw Failure(Store.noRunner) }
            a += ["--amd64", runner]
        }
        let accounts = Run.Accounts(st.root, lower: st.lower)
        var gid = 0
        if !st.user.isEmpty {  // its ids as a container's (Run.lookupUser: a uid's passwd group, a group's name)
            let u = try accounts.lookupUser(st.user)
            gid = u.gid
            a += ["--ids", "\(u.uid):\(u.uid):\(u.uid):\(gid):\(gid):\(gid)"]
        }
        // its supplementary groups and its capabilities, as a container's (Run.userGroups, Docker's default)
        a += ["--caps", String(Run.capDefault, radix: 16)]
        a += ["--groups", try accounts.userGroups(st.user.isEmpty ? "root" : st.user, gid: gid).map(String.init).joined(separator: ",")]
        a += try API.ulimits(["Ulimits": limits])
        for v in volumes { a += ["-v", v] }
        var env: [String] = []
        for k in st.args.keys where st.env[k] == nil { env.append("\(k)=\(st.args[k]!)") }  // ARG values are visible to RUN
        for k in st.env.keys { env.append("\(k)=\(st.env[k]!)") }
        env += extra
        a += ["--lower", st.lower]
        a.append(st.root)
        a += argv
        let wd = Self.cleanPath(st.workdir)
        guard try Self.layerDir(st, wd) != nil else { throw Failure("WORKDIR \(st.workdir) is not a plain directory") }
        // what the step asked for that dockless lacks: said after it, the layer it made perhaps not Docker's
        let lacks = NSTemporaryDirectory() + "dockless-run-\(UUID().uuidString).unsupported"
        defer { unlink(lacks) }
        a.insert(contentsOf: ["--unsupported", lacks], at: 1)
        a.insert(contentsOf: ["--workdir", wd], at: 1)
        let r: Int32
        if let step {
            r = try Run.spawnSelf(a, env: env, in: st.root, stdin: false, output: step.write)
        } else {
            r = try spawn(a, env, st.root)
        }
        let es = Unsupported.read(lacks)
        if !es.isEmpty { warn("dockless build:   unsupported here: \(Unsupported.summary(es))") }
        Unsupported.archive(lacks, image: "(build)", container: "RUN")  // (serve --unsupported-log's)
        if r != 0 { throw Failure("RUN failed (exit \(r))") }
    }
}
