import Darwin
import Foundation

extension BuildCoordinator {
    static func diskUsage() -> Bk_DiskUsage { cacheUsage().report }

    static func prune(all: Bool) -> [Bk_Usage] {
        let usage = cacheUsage()
        if all {
            _ = Store.pruneBuildCache()
            return usage.report.records
        }
        // Keep the lookup keys and timestamps of snapshots shared with images.
        for key in usage.unshared where unlink(Build.Builder.cachePath(key)) == 0 {
            unlink(Build.Builder.cacheStepsPath(key))
            Store.rmrf(Build.Builder.createdDir(key))
        }
        if !usage.unshared.isEmpty { Store.sweepLayers() }
        return usage.report.records.filter { !$0.shared }
    }

    // A snapshot can be referenced by many cache keys. Report each physical
    // layer once. Local image references keep shared layers alive after prune.
    private static func cacheUsage() -> (report: Bk_DiskUsage, unshared: [String]) {
        let root = Store.home + "/b/lcache"
        let fm = FileManager.default
        var seen = Set<String>()
        var report = Bk_DiskUsage()
        var unshared = [String]()
        let images = Store.home + "/i"
        let shared = Set(((try? fm.contentsOfDirectory(atPath: images)) ?? []).filter(Store.isID).flatMap { Store.diffIDs(ofImage: images + "/" + $0) })
        for key in (try? fm.contentsOfDirectory(atPath: root)) ?? [] where Store.isID(key) {
            guard let lines = try? String(contentsOfFile: root + "/" + key, encoding: .utf8) else { continue }
            let diffs = lines.split(separator: "\n").dropFirst().map(String.init)
            if diffs.isEmpty || !shared.isSuperset(of: diffs) { unshared.append(key) }
            for diff in diffs where Store.validDigest(diff) && seen.insert(diff).inserted {
                let id = String(diff.dropFirst(7))
                guard let attrs = try? fm.attributesOfItem(atPath: Store.home + "/layers/" + id),
                    let date = attrs[.creationDate] as? Date, let size = attrs[.size] as? NSNumber
                else { continue }
                let meta = try? fm.attributesOfItem(atPath: Store.home + "/tar-metadata/" + id)
                report.records.append(
                    Bk_Usage.with {
                        $0.id = id
                        $0.created.seconds = Int64(date.timeIntervalSince1970)
                        $0.size = size.int64Value + ((meta?[.size] as? NSNumber)?.int64Value ?? 0)
                        $0.detail = "LLB layer " + diff
                        $0.kind = "regular"
                        $0.shared = shared.contains(diff)
                    })
            }
        }
        return (report, unshared)
    }
}
