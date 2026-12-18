import Darwin
import Foundation

// Keep one checkout per source for the lifetime of Solve. Policy lookup,
// Dockerfile loading and COPY must see the same tree even if a branch moves.
final class BuildSources: @unchecked Sendable {
    static let caps = [
        "source.git", "source.git.fullurl", "source.git.subdir", "source.git.checksum", "source.git.httpauth", "source.git.keepgitdir", "source.git.skipsubmodules",
        "source.git.knownsshhosts", "source.git.mountsshsock",
    ]
    private let lock = NSLock()
    private var roots: [String: String] = [:]
    private let dir = NSTemporaryDirectory() + "dockless-inputs-" + UUID().uuidString
    private var images: [String: (id: String, dir: String, digest: String)] = [:]
    private var commits = [String: String]()

    func materials(arch: String) throws -> [[String: Any]] {
        try lock.withLock {
            var records = [(uri: String, digest: [String: String])]()
            func add(_ uri: String, _ algorithm: String, _ hash: String) throws {
                if let url = URLComponents(string: uri), url.password != nil || (url.user != nil && url.scheme != "ssh") {
                    throw Failure("credential-bearing source URL cannot be attested")
                }
                records.append((uri, [algorithm: hash]))
            }
            for (url, download) in downloads {
                try add(url, "sha256", String(download.digest.dropFirst(7)))
            }
            for (url, commit) in commits { try add(url, commit.count == 40 ? "sha1" : "sha256", commit) }
            for (key, image) in images where key.hasPrefix(arch + "/") {
                let ref = Store.Ref(String(key.dropFirst(arch.count + 1)))
                let hub = ref.registry == "registry-1.docker.io"
                let repo = hub && ref.repo.hasPrefix("library/") ? String(ref.repo.dropFirst(8)) : ref.repo
                let prefix = hub ? "" : ref.registry + "/"
                let tag = ref.tag.hasPrefix("sha256:") ? "" : "@" + ref.tag
                try add("pkg:docker/" + prefix + repo + tag + "?platform=linux%2F" + arch, "sha256", String(image.digest.dropFirst(7)))
            }
            return records.sorted { $0.uri < $1.uri }.map { ["uri": $0.uri, "digest": $0.digest] }
        }
    }

    private var downloads: [String: (path: String, digest: String)] = [:]

    // The frontend, policy lookup and final solve can run in different builders.
    // Keep the same bytes even when the remote tag or URL changes mid-build.
    func policyImage(_ ref: String, arch: String) throws -> (id: String, dir: String, digest: String) {
        try lock.withLock {
            let key = arch + "/" + ref
            if let image = images[key] { return image }
            let image = try Registry.resolveImage(ref, arch: arch)
            images[key] = image
            return image
        }
    }

    func http(_ source: String, checksum: String?, fetch: () throws -> (path: String, digest: String)) throws -> String {
        try lock.withLock {
            if let download = downloads[source] {
                guard checksum == nil || checksum == download.digest else { throw Failure("HTTP source digest mismatch") }
                return download.path
            }
            let download = try fetch()
            guard checksum == nil || checksum == download.digest else { throw Failure("HTTP source digest mismatch") }
            try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
            let path = dir + "/" + UUID().uuidString
            try FileManager.default.copyItem(atPath: download.path, toPath: path)
            downloads[source] = (path, download.digest)
            return path
        }
    }

    private var retained: [String] = []
    func retainDirectory(_ path: String) { lock.withLock { retained.append(path) } }
    deinit {
        Store.rmrf(dir)
        for path in retained { Store.rmrf(path) }
    }

    func snapshot(_ id: String) throws -> String { try snapshot(lower: Store.lower(ofImage: Store.home + "/i/" + id)) }
    // (a chain's: a frontend's solve's result, not an image)
    func snapshot(lower: String?) throws -> String {
        try lock.withLock {
            try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
            guard let lower else { return try Build.Builder.emptyRoot(in: dir) }
            return try Build.Builder.chainRoot(lower, in: dir)
        }
    }

    func resolve(_ source: LLBMessage, session: BuildStream) throws -> String {
        let name = try source.text(1)
        var attrs: [String: String] = [:]
        for bytes in source.all(2) {
            let pair = try LLBMessage(bytes)
            attrs[try pair.text(1)] = try pair.all(2).isEmpty ? "" : pair.text(2)
        }
        return try lock.withLock {
            let key = name + "\n" + Store.sha256(try JSONEncoder().encode(attrs.keys.sorted().map { [$0, attrs[$0]!] }))
            if let path = roots[key] { return path }
            try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
            let path = dir + "/" + UUID().uuidString
            let root: String
            if name.hasPrefix("local://") {
                let local = String(name.dropFirst(8))
                guard !local.isEmpty, local.utf8.allSatisfy({ (33...126).contains($0) }) else { throw Failure("invalid local input") }
                let exclude = try attrs["local.excludepatterns"].map { try JSONDecoder().decode([String].self, from: Data($0.utf8)) } ?? []
                try FileSync.receive(session, name: local, into: path, exclude: exclude)
                root = path
            } else {
                let checkout = try Self.checkout(name, attrs, path, session)
                root = checkout.path
                guard let remote = attrs["git.fullurl"] else { throw Failure("missing Git remote") }
                // The frontend passes the branch and subdirectory in the LLB
                // identifier separately from git.fullurl. Record both for provenance.
                let base = String(remote.prefix { $0 != "#" })
                let uri = base + name.drop { $0 != "#" }
                guard commits[uri] == nil || commits[uri] == checkout.commit else { throw Failure("Git source changed during build") }
                commits[uri] = checkout.commit
            }
            roots[key] = root
            return root
        }
    }

    private static func checkout(_ name: String, _ attrs: [String: String], _ path: String, _ session: BuildStream) throws -> (path: String, commit: String) {
        guard name.hasPrefix("git://"), var full = attrs["git.fullurl"] else { throw Failure("invalid Git source") }
        if !full.contains("://"), full.contains("@"), let colon = full.firstIndex(of: ":") {
            full = "ssh://" + full[..<colon] + "/" + full[full.index(after: colon)...]
        }
        guard var url = URLComponents(string: full), let host = url.host, !host.isEmpty, !host.hasPrefix("-"), url.password == nil else {
            throw Failure("invalid Git URL")
        }
        let ssh = url.scheme == "ssh"
        let localHTTP =
            url.scheme == "http" && ["localhost", "127.0.0.1", "[::1]", "::1"].contains(host)
            && ProcessInfo.processInfo.environment["DOCKLESS_TEST_LOCAL_GIT"] == "1"
        guard ssh || ((url.scheme == "https" || localHTTP) && url.user == nil) else {
            throw Failure("Git contexts require HTTPS or SSH")
        }
        for key in attrs.keys
        where ![
            "git.fullurl", "git.checksum", "git.keepgitdir", "git.authheadersecret", "git.authtokensecret", "git.advice",
            "git.skipsubmodules", "git.mountsshsock", "git.knownsshhosts",
        ].contains(key) {
            throw Failure("unsupported Git attribute " + key)
        }
        url.fragment = nil
        url.query = nil
        guard let remote = url.string else { throw Failure("invalid Git URL") }
        let fragment = name.components(separatedBy: "#").dropFirst().first ?? ""
        let parts = fragment.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: false)
        let ref = parts.first.map(String.init) ?? ""
        guard !ref.hasPrefix("-"), !ref.contains(".."), ref.utf8.allSatisfy({ (33...126).contains($0) && !"~^:?*[\\".utf8.contains($0) }) else { throw Failure("invalid Git ref") }
        let fm = FileManager.default
        try fm.createDirectory(atPath: path, withIntermediateDirectories: false)
        var env = [
            "PATH": "/usr/bin:/bin", "HOME": "/var/empty", "GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_TERMINAL_PROMPT": "0",
            "GIT_ALLOW_PROTOCOL": url.scheme!, "GIT_HTTP_LOW_SPEED_LIMIT": "1", "GIT_HTTP_LOW_SPEED_TIME": "30",
        ]
        var agent: SSHMount?
        defer { agent?.stop() }
        if ssh {
            guard let known = attrs["git.knownsshhosts"], !known.isEmpty, let id = attrs["git.mountsshsock"],
                host.utf8.allSatisfy({ (33...126).contains($0) && !"\\/%".utf8.contains($0) }),
                (url.user ?? "git").utf8.allSatisfy({ (33...126).contains($0) && !"\\/%".utf8.contains($0) })
            else { throw Failure("SSH Git contexts need a host key and an agent from the client") }
            let mount = Build.Mount(type: "ssh", id: id, mode: 0o600, required: true)
            guard let socket = try SSHMount.open(mount, session: session) else { throw Failure("missing SSH agent") }
            agent = socket
            let hosts = socket.path + ".known_hosts"
            try Data(known.utf8).write(to: URL(fileURLWithPath: hosts), options: .withoutOverwriting)
            env["SSH_AUTH_SOCK"] = socket.path
            env["GIT_SSH_VARIANT"] = "ssh"
            env["GIT_SSH_COMMAND"] =
                "/usr/bin/ssh -F /dev/null -oBatchMode=yes -oIdentityFile=none -oForwardAgent=no -oStrictHostKeyChecking=yes -oGlobalKnownHostsFile=/dev/null -oUserKnownHostsFile="
                + hosts
        }
        func git(_ args: [String]) throws -> String {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/usr/bin/git")
            process.arguments = ["-c", "credential.helper=", "-c", "http.followRedirects=false", "-c", "core.hooksPath=/dev/null"] + args
            process.environment = env
            process.currentDirectoryURL = URL(fileURLWithPath: path)
            process.standardInput = FileHandle.nullDevice
            process.standardError = FileHandle.nullDevice
            let pipe = Pipe()
            process.standardOutput = pipe
            try process.run()
            let out = pipe.fileHandleForReading.readDataToEndOfFile()
            process.waitUntilExit()
            guard process.terminationStatus == 0 else { throw Failure("Git " + args[0] + " failed for " + host) }
            return String(decoding: out, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        }
        _ = try git(["init", "-q"])
        let fetch = ["fetch", "-q", "--no-recurse-submodules", "--no-tags", remote, ref.isEmpty ? "HEAD" : ref]
        do {
            _ = try git(fetch)
        } catch {
            if ssh { throw error }
            // Bake uses the full authority for scoped Git credentials.
            let authority = host + (url.port.map { ":" + String($0) } ?? "")
            var header: String?
            for key in ["GIT_AUTH_TOKEN", "GIT_AUTH_HEADER"] {
                if let value = try SessionCall.secret(session, key + "." + authority) ?? SessionCall.secret(session, key) {
                    header = key == "GIT_AUTH_TOKEN" ? "Basic " + (Data("x-access-token:".utf8) + value).base64EncodedString() : String(decoding: value, as: UTF8.self)
                    break
                }
            }
            guard let header, header.utf8.allSatisfy({ (32...126).contains($0) }) else { throw error }
            env["GIT_CONFIG_COUNT"] = "1"
            env["GIT_CONFIG_KEY_0"] = "http." + remote + ".extraHeader"
            env["GIT_CONFIG_VALUE_0"] = "Authorization: " + header
            _ = try git(fetch)
            env.removeValue(forKey: "GIT_CONFIG_VALUE_0")
            env.removeValue(forKey: "GIT_CONFIG_COUNT")
        }
        let commit = try git(["rev-parse", "--verify", "FETCH_HEAD^{commit}"])
        if let checksum = attrs["git.checksum"], checksum.count < 4 || !commit.hasPrefix(checksum) { throw Failure("expected checksum to match \(checksum), got \(commit)") }
        _ = try git(["checkout", "-q", "--detach", commit])
        let modules = attrs["git.skipsubmodules"] != "true" && fm.fileExists(atPath: path + "/.gitmodules")
        if modules {
            // Relative module URLs resolve against origin. Nested fetches use
            // anonymous HTTPS only, without the parent repository's agent.
            env.removeValue(forKey: "SSH_AUTH_SOCK")
            env.removeValue(forKey: "GIT_SSH_COMMAND")
            env["GIT_ALLOW_PROTOCOL"] = localHTTP ? "http" : "https"
            _ = try git(["remote", "add", "origin", remote])
            _ = try git(["submodule", "update", "--init", "--recursive", "--checkout"])
        }
        if attrs["git.keepgitdir"] != "true" {
            try fm.removeItem(atPath: path + "/.git")
            if modules, let files = fm.enumerator(atPath: path) {
                for case let item as String in files where item.hasSuffix("/.git") {
                    files.skipDescendants()
                    try fm.removeItem(atPath: path + "/" + item)
                }
            }
        }
        return (try Build.Builder.inside(path, parts.count == 2 ? String(parts[1]) : "/"), commit)
    }

    static func statFile(_ request: Bk_Read, from root: String) throws -> Bk_StatResponse {
        let file = try Build.Builder.inside(root, request.path)
        var st = stat()
        guard lstat(file, &st) == 0 else { throw Failure("no such file: " + request.path) }
        return Bk_StatResponse.with {
            $0.stat.path = request.path
            $0.stat.size = st.st_size
            $0.stat.mode = UInt32(st.st_mode & 0o777) | (st.st_mode & S_IFMT == S_IFDIR ? 1 << 31 : 0)
        }
    }

    static func read(_ req: Bk_Read, from root: String) throws -> Bk_Content {
        let path = try Build.Builder.inside(root, req.path)
        var st = stat()
        guard lstat(path, &st) == 0, st.st_mode & S_IFMT == S_IFREG else { throw Failure("no such file: " + req.path) }
        let offset = req.range.offset
        let length = req.hasRange ? req.range.length : st.st_size
        guard offset >= 0, length >= 0, length <= 32 << 20 else { throw Failure("invalid file range") }
        let file = try FileHandle(forReadingFrom: URL(fileURLWithPath: path))
        defer { try? file.close() }
        try file.seek(toOffset: UInt64(offset))
        var result = Bk_Content()
        result.data = try file.read(upToCount: Int(length)) ?? Data()
        return result
    }
}

extension LLBGraph {
    var gitSource: LLBMessage? {
        get throws {
            guard vertices.count == 1, let v = vertices.first, v.kind == 3 else { return nil }
            let op = try v.op.message(3)
            return try op.text(1).hasPrefix("git://") ? op : nil
        }
    }
}

extension BuildSources {
    // Downstream targets have their own session and --no-cache setting. They
    // must consume the completed snapshot without replaying the producer.
    static func snapshotDefinition(_ id: String, arch: String, linked: Bool = false) throws -> Data {
        let op = try Bk_Op.with {
            $0.source.identifier = (linked ? "dockless-ref://" : "dockless-image://") + id
            $0.platform.os = "linux"
            $0.platform.arch = arch
        }.serializedData()
        let digest = "sha256:" + Store.sha256(op)
        let result = try Bk_Op.with {
            $0.inputs = [Bk_Input.with { $0.digest = digest }]
        }.serializedData()
        return try Bk_Definition.with {
            $0.ops = [op, result]
            // BuildKit treats definitions without metadata as nil.
            $0.metadata[digest] = Bk_OpMetadata.with { $0.description_p["llb.customname"] = "load completed build target" }
            $0.metadata["sha256:" + Store.sha256(result)] = Bk_OpMetadata()
        }.serializedData()
    }
}
