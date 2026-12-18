import Foundation

// The times a Dockerfile build's image config carries, as BuildKit's image exporter sets them
// (exporter/containerimage/writer.go: normalizeLayersAndHistory, then patchImageConfig). The
// frontend leaves `created` out, and each history item's time too unless SOURCE_DATE_EPOCH is set:
// the exporter fills them from the layers' creation times. The solver keeps each step's layer time
// (its cache entry's, so a build all from the cache gives the same times, and the same image, again;
// an external cache's records carry them as BuildKit's do).
enum ImageTimes {
    typealias JSON = [String: Any]
    static let exporterComment = "buildkit.exporter.image.v0"
    // the frontend's result metadata: SOURCE_DATE_EPOCH as it resolved it, and the base image's config
    static let epochKey = "source.date.epoch"
    static let baseConfigKey = "containerimage.base.config"
    // beside a solved snapshot's config: a line for each step from its image, the time of the layer it
    // made, or "-" (the solver makes none for a step that changes nothing, where BuildKit makes an empty one)
    static let stepsFile = "steps"
    static func writeSteps(_ steps: [String?], to dir: String) { writeSteps(steps, file: dir + "/" + stepsFile) }
    static func readSteps(_ dir: String) -> [String?]? { readSteps(file: dir + "/" + stepsFile) }
    static func writeSteps(_ steps: [String?], file: String) {
        try? steps.map { ($0 ?? "-") + "\n" }.joined().write(toFile: file, atomically: true, encoding: .utf8)
    }
    static func readSteps(file: String) -> [String?]? {
        guard let text = try? String(contentsOfFile: file, encoding: .utf8) else { return nil }
        return text.split(separator: "\n").map { $0 == "-" ? nil : String($0) }
    }
    // steps whose layers are now a restored chain's: the steps that made layers take, from the last
    // back, the times of the chain's layers from its top (nil: a time not recorded, kept as it was)
    static func realign(_ steps: [String?], layerTimes: [String?]) -> [String?] {
        var out = steps
        var times = layerTimes[...]
        for i in out.indices.reversed() where out[i] != nil {
            guard let t = times.popLast() else { break }
            if let t { out[i] = t }
        }
        return out
    }
    // a time as Go writes one, to the nanosecond
    static func format(_ t: timespec) -> String {
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime]
        return String(f.string(from: Date(timeIntervalSince1970: TimeInterval(t.tv_sec))).dropLast()) + String(format: ".%09ldZ", t.tv_nsec)
    }
    static func now() -> String {
        var t = timespec()
        clock_gettime(CLOCK_REALTIME, &t)
        return format(t)
    }
    static func fileTime(_ path: String) -> String? {
        var st = stat()
        return stat(path, &st) == 0 ? format(st.st_mtimespec) : nil
    }
    // a time from a cache record or a config: none for Go's zero time
    static func given(_ s: String?) -> String? {
        guard let s, let t = API.time(s), t.seconds > -62_135_596_800 else { return nil }
        return s
    }

    // layers: the image's diff IDs counted; layerTime: when its new layers were made (nil: none);
    // epoch: SOURCE_DATE_EPOCH, which no history time nor the image's time may pass (but the base
    // image's own history, kept as it is); base: the base image's config, from the frontend; steps:
    // for each step since the image, its layer's time or nil for none, the last items with layers
    // being those steps' (their layers' own times, BuildKit's layers' creation times)
    static func patch(_ config: inout JSON, layers: Int, layerTime: String?, epoch: Int64?, base: JSON?, steps: [String?]? = nil) {
        // (an image made with no time, as an unclamped solve's metadata-only image is, says null: none)
        if config["created"] is NSNull { config["created"] = nil }
        let given = config["history"] as? [JSON]
        var history = given ?? []
        // the last items with layers are the steps': those that made none have none; the base image's
        // items before them are made to match its layers (an image with no history, or one a dockless
        // before 0.6 built, which kept items for steps that made no layer)
        let withLayers = history.indices.filter { !isEmpty(history[$0]) }
        let made = steps?.filter { $0 != nil }.count ?? 0
        if let steps, withLayers.count >= steps.count, layers >= made {
            let own = withLayers.suffix(steps.count)
            for (j, item) in own.enumerated() {
                if let t = steps[j] {
                    if history[item]["created"] == nil { history[item]["created"] = t }
                } else {
                    history[item]["empty_layer"] = true
                }
            }
            let cut = own.first ?? history.count
            let baseItems = history[..<cut].indices.filter { !isEmpty(history[$0]) }
            let baseLayers = layers - made
            for i in baseItems.dropFirst(baseLayers) { history[i]["empty_layer"] = true }
            let missing = (0..<max(0, baseLayers - baseItems.count)).map { _ in ["created_by": "created by buildkit", "comment": exporterComment] as JSON }
            history.insert(contentsOf: missing, at: cut)
        }
        // normalizeLayersAndHistory: as many history items with layers as the image has layers
        var historyLayers = history.filter { !isEmpty($0) }.count
        if historyLayers > layers {
            var counted = 0
            for i in history.indices where !isEmpty(history[i]) {
                if counted >= layers { history[i]["empty_layer"] = true } else { counted += 1 }
            }
            historyLayers = layers
        }
        for _ in historyLayers..<max(historyLayers, layers) {
            var item: JSON = ["created_by": "created by buildkit", "comment": exporterComment]
            item["created"] = layerTime
            history.append(item)
        }
        for i in history.indices where !isEmpty(history[i]) && history[i]["created"] == nil {
            history[i]["created"] = layerTime
        }
        // an item without a time takes the first new layer's (not a base layer's, for the first
        // metadata instruction after FROM), or the time of the item before it once past that
        var created: Any?
        var missing = false
        for item in history {
            if let t = item["created"] {
                created = t
                if missing { break }
            } else {
                missing = true
            }
        }
        missing = false
        for i in history.indices {
            if let t = history[i]["created"] {
                if missing { created = t }
            } else {
                missing = true
                history[i]["created"] = created
            }
        }
        if let epoch {
            let limit = API.Time(seconds: Int(epoch), nanos: 0)
            let text = format(epoch)
            let baseHistory = base?["history"] as? [JSON] ?? []
            var diverged = false
            for i in history.indices {
                // the base image's layers keep their times (moby/buildkit#4614)
                if !diverged, base != nil, i < baseHistory.count, NSDictionary(dictionary: history[i]).isEqual(to: baseHistory[i]) { continue }
                diverged = true
                if let t = history[i]["created"] as? String, let d = API.time(t), d <= limit { continue }
                history[i]["created"] = text
            }
            if let t = config["created"] as? String, let d = API.time(t), d > limit { config["created"] = text }
        }
        if given != nil || !history.isEmpty { config["history"] = history }
        if config["created"] == nil {
            config["created"] = history.last { $0["created"] != nil }?["created"] ?? NSNull()
        }
    }

    static func isEmpty(_ item: JSON) -> Bool { item["empty_layer"] as? Bool == true }

    static func format(_ epoch: Int64) -> String {
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime]
        return f.string(from: Date(timeIntervalSince1970: TimeInterval(epoch)))
    }

    // SOURCE_DATE_EPOCH: seconds since 1970; "" is none
    static func parseEpoch(_ text: String, key: String) throws -> Int64? {
        if text.isEmpty { return nil }
        guard let value = Int64(text) else { throw Failure("invalid \(key): \(text)") }
        return value
    }

    // the epoch an exporter gets: its source-date-epoch (an empty one: none, the frontend's dropped
    // too, as BuildKit's), else a numeric SOURCE_DATE_EPOCH build argument (BuildKit's controller
    // copies it to each exporter); nil: not given, the frontend's (one it resolved itself) if any
    static func exporterEpoch(_ exporter: Bk_Exporter, options: [String: String]) throws -> Int64?? {
        if let value = exporter.attrs["source-date-epoch"] { return .some(try parseEpoch(value, key: "source-date-epoch")) }
        if let value = options["build-arg:SOURCE_DATE_EPOCH"], let epoch = Int64(value) { return epoch }
        return nil
    }
    // the epoch the solve makes its images with: the one every exporter of an image gets; nil when
    // they differ (each output applies its own: unclamped)
    static func sharedEpoch(_ exporters: [Bk_Exporter], options: [String: String]) throws -> (epoch: Int64??, unclamped: Bool) {
        let images = exporters.filter { ["image", "moby", "oci", "docker"].contains($0.kind) }
        let epochs = try images.map { try exporterEpoch($0, options: options) }
        guard let first = epochs.first else {
            if let value = options["build-arg:SOURCE_DATE_EPOCH"], let epoch = Int64(value) { return (epoch, false) }
            return (nil, false)
        }
        return epochs.allSatisfy({ $0 == first }) ? (first, false) : (.some(nil), true)
    }

    // an exporter's boolean option, as Go's strconv.ParseBool reads one
    static func bool(_ value: String?, key: String) throws -> Bool {
        guard let value else { return false }
        if ["1", "t", "T", "TRUE", "true", "True"].contains(value) { return true }
        if ["0", "f", "F", "FALSE", "false", "False"].contains(value) { return false }
        throw Failure("invalid \(key): \(value)")
    }

    // beside a built image: how many of its layers are its base image's (which rewrite-timestamp
    // leaves as they are)
    // (and how many of its history items are the base image's, which no epoch changes)
    static let baseFile = "base"
    static let baseHistoryFile = "base-history"
    static func writeNumber(_ value: Int64?, _ name: String, to dir: String) {
        guard let value else { return }
        try? String(value).write(toFile: dir + "/" + name, atomically: true, encoding: .utf8)
    }
    static func readNumber(_ name: String, _ dir: String) -> Int64? {
        (try? String(contentsOfFile: dir + "/" + name, encoding: .utf8)).flatMap { Int64($0) }
    }
    // the base image's history items of an image's config (those an epoch leaves as they are), as its
    // frontend recorded them (nil: no record)
    static func baseHistory(_ config: JSON, _ dir: String) -> JSON? {
        guard let n = readNumber(baseHistoryFile, dir), n > 0 else { return nil }
        return ["history": Array((config["history"] as? [JSON] ?? []).prefix(Int(n)))]
    }
    // an image with its config's times clamped to epoch (the base image's history kept): another
    // output's of an unclamped solve; the same image for none (hold: the build a new one is held by)
    static func clamped(_ id: String, epoch: Int64?, hold: String? = nil) throws -> String {
        guard let epoch else { return id }
        let dir = Store.home + "/i/" + id
        guard var config = try JSONSerialization.jsonObject(with: Data(contentsOf: URL(fileURLWithPath: dir + "/config.json"))) as? JSON else {
            throw Failure("invalid image config")
        }
        let diffs = Store.diffIDs(ofImage: dir)
        patch(&config, layers: diffs.count, layerTime: nil, epoch: epoch, base: baseHistory(config, dir))
        let new = try Store.registerLayers(
            chain: Store.lower(ofImage: dir), config: JSONSerialization.data(withJSONObject: config, options: [.sortedKeys, .withoutEscapingSlashes]), tag: nil,
            hold: hold)
        copyRecords(from: dir, to: Store.home + "/i/" + new)
        return new
    }
    // what is kept beside an image for its times, given to another made of it
    static func copyRecords(from: String, to: String) {
        if let steps = readSteps(from) { writeSteps(steps, to: to) }
        writeNumber(readNumber(baseFile, from), baseFile, to: to)
        writeNumber(readNumber(baseHistoryFile, from), baseHistoryFile, to: to)
    }

    // the config BuildKit's exporter gives a raw LLB result (no frontend, so no image config):
    // its default one, a history item for each layer (the base image's described as pulled, each
    // step's as BuildKit describes it) and the image time the last layer's; inlineCache: the
    // solver's inline cache records, kept
    static func rawConfig(_ st: Build.Stage, epoch: Int64?, inlineCache: String? = nil) throws -> Data {
        let own = zip(st.steps, st.notes.count == st.steps.count ? st.notes : st.steps.map { _ in nil }).compactMap { t, note in
            t.map { (created: Optional($0), by: note ?? "created by buildkit") }
        }
        let base = st.baseLayers.prefix(max(0, st.diffs.count - own.count))
        let missing = (0..<max(0, st.diffs.count - own.count - base.count)).map { _ in (created: String?.none, by: "created by buildkit") }
        let history: [JSON] = (Array(base) + missing + own).map { layer in
            var item: JSON = ["created_by": layer.by, "comment": exporterComment]
            item["created"] = layer.created
            return item
        }
        var config: JSON = [
            "architecture": st.arch, "os": "linux", "rootfs": ["type": "layers", "diff_ids": st.diffs] as JSON,
            "config": ["Env": ["PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"], "WorkingDir": "/"] as JSON, "history": history,
        ]
        config[ExternalCache.inlineKey] = inlineCache
        patch(&config, layers: st.diffs.count, layerTime: nil, epoch: epoch, base: nil)
        return try JSONSerialization.data(withJSONObject: config, options: [.sortedKeys, .withoutEscapingSlashes])
    }
}
