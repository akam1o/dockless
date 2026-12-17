// Volumes, healthchecks, images and the system as the API shows them.
import Darwin
import Foundation

// ---- volumes: name stores under ~/.dockless/store.noindex/v, or the older directories under ~/.dockless/volumes
// (what `dockless run -v NAME:...` uses too, Store.volume), their labels and creation time kept under api/volumes
extension API {
    static var volumesDir: String { "\(Store.home)/volumes" }
    static func volumeMeta(_ name: String) -> String { "\(dir)/volumes/\(name).json" }

    static func validVolumeName(_ n: String) -> Bool {
        !n.isEmpty && n.utf8.count <= 200 && !n.hasPrefix(".")
            && n.utf8.allSatisfy { ($0 >= 48 && $0 <= 57) || ($0 >= 65 && $0 <= 90) || ($0 >= 97 && $0 <= 122) || $0 == 95 || $0 == 46 || $0 == 45 }
    }
    // its record (the directory itself is made on first use, so a new volume starts as a copy of what
    // the image has where it is mounted, as Docker's do)
    static func ensureVolume(_ name: String, labels: [String: String], anonymous: Bool = false) throws {
        guard validVolumeName(name) else { throw APIError(400, "invalid volume name \(name)") }
        if load(volumeMeta(name)) == nil {
            save(["Name": name, "Labels": labels, "CreatedAt": now(), "Driver": "local", "Anonymous": anonymous], volumeMeta(name))
            event("volume", "create", id: name, attrs: ["driver": "local"])
        }
    }
    static func volumeNames() -> [String] {
        let dirs = ([volumesDir, "\(Store.home)/store.noindex/v"].flatMap { (try? FileManager.default.contentsOfDirectory(atPath: $0)) ?? [] })
            .filter { validVolumeName($0) }
        let metas = ((try? FileManager.default.contentsOfDirectory(atPath: "\(dir)/volumes")) ?? []).filter { $0.hasSuffix(".json") }.map { String($0.dropLast(5)) }
        return Array(Set(dirs + metas)).sorted()
    }
    static func volume(_ name: String) -> [String: Any]? {
        let m = load(volumeMeta(name))
        guard m != nil || Store.isDir(Store.volume(name)) else { return nil }
        return [
            "Name": name, "Driver": "local", "Mountpoint": Store.volume(name), "Labels": m?["Labels"] ?? [String: String](), "Scope": "local",
            "Options": [String: String](), "CreatedAt": m?["CreatedAt"] as? String ?? volumeDirTime(name),
        ]
    }
    // a volume without a record (one `dockless run -v NAME:...` made): when its directory was made
    // (Docker's local driver reports the directory's time)
    static func volumeDirTime(_ name: String) -> String {
        var st = stat()
        guard stat(Store.volume(name), &st) == 0 else { return now() }
        return iso(Date(timeIntervalSince1970: TimeInterval(st.st_birthtimespec.tv_sec)))
    }
    // lock held
    static func volumeUsers(_ name: String) -> [Ctr] {
        guard validVolumeName(name) else { return [] }
        return containers.values.filter { c in c.mounts.contains { $0.volumeName == name } }
    }
    static func removeVolume(_ name: String) {
        guard validVolumeName(name) else { return }
        Store.rmrf("\(volumesDir)/\(name)")
        Store.removeRoot("\(Store.home)/store.noindex/v/\(name)")
        unlink(volumeMeta(name))
        event("volume", "destroy", id: name, attrs: ["driver": "local"])
    }
}

// a probe's output, from its reader threads (under its lock); stop: their reading over, timedOut: past its timeout
final class OutBox: @unchecked Sendable {
    var d = Data()
    var stop = false
    var timedOut = false
}

// ---- healthchecks, run by the server while a container runs: its Healthcheck's test as an exec
extension API {
    static func healthTest(_ h: Any) -> [String]? {
        guard let t = (h as? [String: Any])?["Test"] as? [String], let k = t.first else { return nil }
        switch k {
        case "CMD": return t.count > 1 ? Array(t.dropFirst()) : nil
        case "CMD-SHELL": return t.count > 1 ? ["/bin/sh", "-c", t[1]] : nil
        default: return nil
        }
    }

}

// ---- images, from the store
extension API {
    static let pullLock = NSLock()  // the store's unpacking is per process: one pull at a time

    // how Docker shows a reference: alpine:3.22, user/app:1, ghcr.io/o/r:tag
    static func familiar(_ s: String) -> String {
        let r = Store.Ref(s)
        let name = r.registry == "registry-1.docker.io" ? (r.repo.hasPrefix("library/") ? String(r.repo.dropFirst(8)) : r.repo) : "\(r.registry)/\(r.repo)"
        return r.tag.hasPrefix("sha256:") ? "\(name)@\(r.tag)" : "\(name):\(r.tag)"
    }
    // the store's references by image id, as Docker names them: a tag on each platform's image under it,
    // as docker images lists a tag of containerd's store once per platform
    static func imageRefs() -> [String: [String]] {
        var out: [String: [String]] = [:]
        let d = "\(Store.home)/refs"
        for f in (try? FileManager.default.contentsOfDirectory(atPath: d)) ?? [] where !f.hasPrefix(".") {
            let id = Store.refID("\(d)/\(f)")
            guard Store.isID(id) else { continue }
            if let n = Store.refName("\(d)/\(f)") {
                for i in Set(Store.refImages("\(d)/\(f)").values) { out[i, default: []].append(familiar(n)) }
            } else if f.hasPrefix("registry-1.docker.io_library_") {  // from before names were kept: library/NAME_TAG
                let rest = f.dropFirst("registry-1.docker.io_library_".count)
                if let u = rest.lastIndex(of: "_") { out[id, default: []].append("\(rest[..<u]):\(rest[rest.index(after: u)...])") }
            }
        }
        return out
    }
    static func imageConfigJSON(_ id: String) -> [String: Any] {
        load("\(Store.home)/i/\(id)/config.json") ?? [:]
    }
    static func imageSize(_ id: String) -> Int {
        let cache = "\(Store.home)/i/\(id)/size"
        if let s = try? String(contentsOfFile: cache, encoding: .utf8), let n = Int(s.trimmingCharacters(in: .whitespacesAndNewlines)) { return n }
        let dir = "\(Store.home)/i/\(id)"
        var n = 0  // its layers' contents
        for d in Store.diffIDs(ofImage: dir) {
            var st = stat()
            if stat("\(Store.home)/layers/\(d.dropFirst(7))", &st) == 0 { n += Int(st.st_size) }
        }
        try? "\(n)\n".write(toFile: cache, atomically: true, encoding: .utf8)
        return n
    }
    static func imageIDs() -> [String] {
        ((try? FileManager.default.contentsOfDirectory(atPath: "\(Store.home)/i")) ?? []).filter { Store.isID($0) && Store.isImage("\(Store.home)/i/\($0)") }
    }
    // an image id from a reference, an id or sha256:id
    static func imageID(_ ref: String) -> String? {
        let r = ref.hasPrefix("sha256:") ? String(ref.dropFirst(7)) : ref
        return Store.imageDir(r).map { ($0 as NSString).lastPathComponent }
    }
    static func imageSummary(_ id: String, _ refs: [String], config: [String: Any]? = nil) -> [String: Any] {
        let cfg = config ?? imageConfigJSON(id)
        return [
            "Id": "sha256:\(id)", "ParentId": "", "RepoTags": refs, "RepoDigests": [String](), "Created": imageCreated(cfg),
            "Size": imageSize(id), "SharedSize": -1, "Labels": (cfg["config"] as? [String: Any])?["Labels"] ?? [String: String](), "Containers": -1,
        ]
    }
    // as Docker's: no Created when the config has no time (not the time of the question); Comment,
    // the last history item's; LastTagTime, when a reference to it was last set, as containerd's
    // image store keeps it (or 1970's, as it starts from, for an image no reference names)
    static func imageInspect(_ id: String, _ refs: [String]) -> [String: Any] {
        let cfg = imageConfigJSON(id)
        var out: [String: Any] = [
            "Id": "sha256:\(id)", "RepoTags": refs, "RepoDigests": [String](), "Parent": "",
            "Comment": cfg["comment"] as? String ?? ((cfg["history"] as? [[String: Any]])?.last?["comment"] as? String ?? ""),
            "DockerVersion": cfg["docker_version"] as? String ?? "", "Author": cfg["author"] as? String ?? "", "Config": cfg["config"] ?? [String: Any](),
            "Architecture": cfg["architecture"] as? String ?? "arm64", "Os": cfg["os"] as? String ?? "linux",
            "Size": imageSize(id), "GraphDriver": ["Name": "dockless", "Data": [String: String]()],
            "RootFS": ["Type": "layers", "Layers": (cfg["rootfs"] as? [String: Any])?["diff_ids"] ?? [String]()],
            "Metadata": ["LastTagTime": iso(lastTagTime(id) ?? Date(timeIntervalSince1970: 0))],
        ]
        if let created = cfg["created"] as? String, !created.isEmpty { out["Created"] = created }
        if let variant = cfg["variant"] as? String, !variant.isEmpty { out["Variant"] = variant }
        return out
    }
    // the config's time in seconds, 0 without one (as Docker's image list)
    static func imageCreated(_ cfg: [String: Any]) -> Int { (cfg["created"] as? String).flatMap(time)?.seconds ?? 0 }
    // the latest time a reference file naming the image was written (a tag, a build's, a pull's)
    static func lastTagTime(_ id: String) -> Date? {
        let d = "\(Store.home)/refs"
        var latest: Date?
        for f in (try? FileManager.default.contentsOfDirectory(atPath: d)) ?? [] where !f.hasPrefix(".") {
            let path = "\(d)/\(f)"
            guard Store.refID(path) == id || Store.refImages(path).values.contains(id) else { continue }
            var st = stat()
            guard stat(path, &st) == 0 else { continue }
            let t = Date(timeIntervalSince1970: TimeInterval(st.st_mtimespec.tv_sec) + TimeInterval(st.st_mtimespec.tv_nsec) / 1e9)
            if latest.map({ t > $0 }) ?? true { latest = t }
        }
        return latest
    }
    // docker history: the config's history, newest first, each item with a layer the size of its
    // layer; the image's id and tags on the newest, <missing> below (as for a pulled image: the
    // store keeps no parent images); none without history, as Docker's
    static func imageHistory(_ id: String, _ refs: [String]) -> [[String: Any]] {
        let cfg = imageConfigJSON(id)
        let diffs = ((cfg["rootfs"] as? [String: Any])?["diff_ids"] as? [String]) ?? []
        var out: [[String: Any]] = []
        var layer = 0
        for item in (cfg["history"] as? [[String: Any]]) ?? [] {
            var size = 0
            if item["empty_layer"] as? Bool != true {
                // (an image built before 0.6 can have more items with layers than layers, where
                // Docker's would be refused: the ones over have none)
                var st = stat()
                if layer < diffs.count, stat("\(Store.home)/layers/\(diffs[layer].dropFirst(7))", &st) == 0 { size = Int(st.st_size) }
                layer += 1
            }
            out.append(
                [
                    "Id": "<missing>", "Created": (item["created"] as? String).flatMap(time)?.seconds ?? 0,
                    "CreatedBy": item["created_by"] as? String ?? "", "Comment": item["comment"] as? String ?? "", "Size": size, "Tags": NSNull(),
                ])
        }
        out.reverse()
        if !out.isEmpty {
            out[0]["Id"] = "sha256:\(id)"
            out[0]["Tags"] = refs.isEmpty ? NSNull() : refs
        }
        return out
    }
}

// ---- the system
extension API {
    static func versionInfo() -> [String: Any] {
        var u = utsname()
        uname(&u)
        let kernel = withUnsafeBytes(of: &u.release) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        return [
            "Platform": ["Name": "dockless"], "Version": serverVersion, "ApiVersion": version, "MinAPIVersion": minVersion, "Os": "linux", "Arch": "arm64",
            "KernelVersion": kernel, "GoVersion": "", "GitCommit": "dockless", "BuildTime": "", "Experimental": false,
            "Components": [["Name": "Engine", "Version": serverVersion, "Details": ["ApiVersion": version, "MinAPIVersion": minVersion, "Os": "linux", "Arch": "arm64"]]],
        ]
    }
    // lock held
    static func info() -> [String: Any] {
        var ncpu = 1
        var mem: UInt64 = 0
        var l = MemoryLayout<Int>.size
        sysctlbyname("hw.ncpu", &ncpu, &l, nil, 0)
        l = MemoryLayout<UInt64>.size
        sysctlbyname("hw.memsize", &mem, &l, nil, 0)
        let cs = containers.values
        return [
            "ID": Store.sha256(Data(Store.home.utf8)), "Containers": cs.count, "ContainersRunning": cs.filter { $0.state == "running" }.count,
            "ContainersPaused": 0, "ContainersStopped": cs.filter { $0.state != "running" }.count, "Images": imageIDs().count, "Driver": "dockless",
            "DriverStatus": [[String]](), "DockerRootDir": Store.home, "OperatingSystem": "dockless", "OSType": "linux", "OSVersion": "", "Architecture": "aarch64",
            "KernelVersion": versionInfo()["KernelVersion"] ?? "", "NCPU": ncpu, "MemTotal": mem, "Name": ProcessInfo.processInfo.hostName, "ServerVersion": serverVersion,
            "Labels": [String](), "ExperimentalBuild": false, "SecurityOptions": [String](), "CgroupDriver": "none", "CgroupVersion": "2", "LoggingDriver": "json-file",
            "Plugins": ["Volume": ["local"], "Network": ["bridge", "host", "null"], "Log": ["json-file"]], "MemoryLimit": false, "SwapLimit": false,
            "IndexServerAddress": "https://index.docker.io/v1/", "RegistryConfig": ["IndexConfigs": [String: Any](), "InsecureRegistryCIDRs": [String]()],
            "Runtimes": ["dockless": ["path": Run.selfPath]], "DefaultRuntime": "dockless", "Swarm": ["LocalNodeState": "inactive"], "LiveRestoreEnabled": false,
            "SystemTime": now(), "Isolation": "", "InitBinary": "docker-init", "InitCommit": ["ID": "de40ad0"], "ProductLicense": "", "Warnings": [String](),
        ]
    }
}
