import Foundation

// The times a Dockerfile build's image config carries, as BuildKit's image exporter sets them
// (exporter/containerimage/writer.go: normalizeLayersAndHistory, then patchImageConfig). The
// frontend leaves `created` out, and each history item's time too unless SOURCE_DATE_EPOCH is set:
// the exporter fills them from the layers' creation times. Dockless has one time for the layers a
// build adds, its result snapshot's (kept with the snapshot, so a build all from the cache gives
// the same time, and the same image, again).
enum ImageTimes {
    typealias JSON = [String: Any]
    static let exporterComment = "buildkit.exporter.image.v0"
    // the frontend's result metadata: SOURCE_DATE_EPOCH as it resolved it, and the base image's config
    static let epochKey = "source.date.epoch"
    static let baseConfigKey = "containerimage.base.config"
    // beside a solved snapshot's config: a "1" or "0" for each step from its image, whether it made a
    // layer (the solver makes none for a step that changes nothing, where BuildKit makes an empty one)
    static let stepsFile = "steps"

    // layers: the image's diff IDs counted; layerTime: when its new layers were made (nil: none);
    // epoch: SOURCE_DATE_EPOCH, which no history time nor the image's time may pass (but the base
    // image's own history, kept as it is); base: the base image's config, from the frontend; steps:
    // whether each step since the image made a layer, the last items with layers being those steps'
    static func patch(_ config: inout JSON, layers: Int, layerTime: String?, epoch: Int64?, base: JSON?, steps: [Bool]? = nil) {
        let given = config["history"] as? [JSON]
        var history = given ?? []
        // the last items with layers are the steps': those that made none have none; the base image's
        // items before them are made to match its layers (an image with no history, or one a dockless
        // before 0.6 built, which kept items for steps that made no layer)
        let withLayers = history.indices.filter { !isEmpty(history[$0]) }
        let made = steps?.filter { $0 }.count ?? 0
        if let steps, withLayers.count >= steps.count, layers >= made {
            let own = withLayers.suffix(steps.count)
            for (j, item) in own.enumerated() where !steps[j] { history[item]["empty_layer"] = true }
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

    // the epoch the exporters get: an exporter's source-date-epoch, else a numeric
    // SOURCE_DATE_EPOCH build argument (BuildKit's controller copies it to each exporter); nil: the
    // frontend's (one it resolved itself), if any
    static func exporterEpoch(_ exporters: [Bk_Exporter], options: [String: String]) throws -> Int64? {
        for exporter in exporters {
            if let value = exporter.attrs["source-date-epoch"] { return try parseEpoch(value, key: "source-date-epoch") }
        }
        if let value = options["build-arg:SOURCE_DATE_EPOCH"], let epoch = Int64(value) { return epoch }
        return nil
    }
}
