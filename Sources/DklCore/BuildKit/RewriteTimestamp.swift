import CDockless
import DocklessKit
import Foundation

// An image output's rewrite-timestamp=true: the layers the build made, with every file time later than
// SOURCE_DATE_EPOCH set to it, as BuildKit's exporter rewrites them (the base image's layers, whose diff
// IDs are the base's, stay as they are). New layers, so new diff IDs and a new image.
enum RewriteTimestamp {
    // the image's id after the rewrite (the same one when it has no layers of its own, or no record of
    // which are its own: the base image's are never rewritten); its config's times clamped to the
    // epoch too (an output's own epoch may be earlier than the one the build made it with); hold: the
    // build a new image is held by
    static func image(_ id: String, epoch: Int64, hold: String? = nil) throws -> String {
        let dir = Store.home + "/i/" + id
        let data = try Data(contentsOf: URL(fileURLWithPath: dir + "/config.json"))
        guard var config = try JSONSerialization.jsonObject(with: data) as? [String: Any] else { throw Failure("invalid image config") }
        let diffs = Store.diffIDs(ofImage: dir)
        let steps = ImageTimes.readSteps(dir)
        // the base image's layers: as the frontend gave them, else those before the steps' own
        let own = steps.map { s in max(0, diffs.count - s.compactMap { $0 }.count) }
        let keep = ImageTimes.readNumber(ImageTimes.baseFile, dir).map { min(Int($0), diffs.count) } ?? own ?? diffs.count
        guard keep < diffs.count else { return id }
        let chains = Store.chainIDs(diffs).map { Store.home + "/chains/" + $0.dropFirst(7) }
        let pin = "rewrite-" + UUID().uuidString
        Store.withLayersLock(exclusive: false) { Store.pin(pin, chains, layers: diffs) }
        defer { Store.unpin(pin) }
        let work = NSTemporaryDirectory() + "dockless-rewrite-" + UUID().uuidString
        Store.mkdirs(work)
        defer { Store.rmrf(work) }
        var out = Array(diffs.prefix(keep))
        var parent = keep > 0 ? chains[keep - 1] : nil
        Store.mkdirs(Store.home + "/chains")
        for diff in diffs.dropFirst(keep) {
            let hex = String(diff.dropFirst(7))
            let gz = work + "/layer.tar.gz"
            let tar = work + "/layer.tar"
            let rewritten = work + "/rewritten.tar"
            defer { [gz, tar, rewritten].forEach { unlink($0) } }
            guard dkl_export_gzip(Store.home + "/tar-metadata/" + hex, Store.home + "/layers/" + hex, hex, gz) == 0 else {
                throw Failure("cannot reconstruct layer \(diff) for rewrite-timestamp")
            }
            try gunzip(gz, to: tar)
            try clamp(tar, to: rewritten, epoch: epoch)
            let newDiff = "sha256:" + (try OCIOutput.fileDigest(rewritten))
            out.append(newDiff)
            let chain = Store.home + "/chains/" + Store.chainIDs(out).last!.dropFirst(7)
            try Store.withLayersLock(exclusive: false) {
                if !Layers.chainOK(chain) { try Layers.importLayer(parent: parent, blob: rewritten, diffID: newDiff, out: chain) }
                Store.pin(pin, [chain], layers: [newDiff])
            }
            parent = chain
        }
        var rootfs = config["rootfs"] as? [String: Any] ?? ["type": "layers"]
        rootfs["diff_ids"] = out
        config["rootfs"] = rootfs
        // (the base image's history items kept as they are: all the frontend recorded, its metadata
        // ones after its last layer too; else, with no record, those up to its last layer's)
        let history = config["history"] as? [[String: Any]] ?? []
        var counted = 0
        let baseItems = history.prefix { item in
            if counted >= keep { return false }
            if !ImageTimes.isEmpty(item) { counted += 1 }
            return true
        }
        let base = ImageTimes.baseHistory(config, dir) ?? (keep > 0 ? ["history": Array(baseItems)] : nil)
        ImageTimes.patch(&config, layers: out.count, layerTime: nil, epoch: epoch, base: base)
        let new = try Store.registerLayers(
            chain: parent, config: JSONSerialization.data(withJSONObject: config, options: [.sortedKeys, .withoutEscapingSlashes]), tag: nil, hold: hold)
        ImageTimes.copyRecords(from: dir, to: Store.home + "/i/" + new)
        ImageTimes.writeNumber(Int64(keep), ImageTimes.baseFile, to: Store.home + "/i/" + new)
        return new
    }

    static func gunzip(_ from: String, to: String) throws {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/gzip")
        p.arguments = ["-dc", from]
        p.environment = [:]
        FileManager.default.createFile(atPath: to, contents: nil)
        let out = try FileHandle(forWritingTo: URL(fileURLWithPath: to))
        defer { try? out.close() }
        p.standardOutput = out
        p.standardInput = FileHandle.nullDevice
        try p.run()
        p.waitUntilExit()
        guard p.terminationStatus == 0 else { throw Failure("cannot decompress layer for rewrite-timestamp") }
    }

    // a tar's headers with times later than epoch set to it: ustar mtime fields, and PAX mtime, atime
    // and ctime records (their headers' sizes and checksums made anew); file data copied as it is
    static func clamp(_ from: String, to: String, epoch: Int64) throws {
        guard let input = FileHandle(forReadingAtPath: from) else { throw Failure("cannot read layer") }
        defer { try? input.close() }
        FileManager.default.createFile(atPath: to, contents: nil)
        let output = try FileHandle(forWritingTo: URL(fileURLWithPath: to))
        defer { try? output.close() }
        func read(_ n: Int) throws -> Data {
            let d = try input.read(upToCount: n) ?? Data()
            guard d.count == n else { throw Failure("truncated layer tar") }
            return d
        }
        var paxSize: Int?  // the size a PAX header gave the entry after it
        while let block = try input.read(upToCount: 512), !block.isEmpty {
            guard block.count == 512 else { throw Failure("truncated layer tar") }
            var header = [UInt8](block)
            if header.allSatisfy({ $0 == 0 }) {  // the end: the rest as it is
                try output.write(contentsOf: block)
                while let rest = try input.read(upToCount: 1 << 20), !rest.isEmpty { try output.write(contentsOf: rest) }
                break
            }
            let pax = header[156] == UInt8(ascii: "x") || header[156] == UInt8(ascii: "g")
            let ustarSize = Int(try number(header[124..<136]))
            let size = pax ? ustarSize : paxSize ?? ustarSize
            if !pax { paxSize = nil }
            let padded = (size + 511) / 512 * 512
            if let t = try? number(header[136..<148]), t > epoch { put(&header, 136, 12, epoch) }
            if pax {
                let records = try read(padded).prefix(size)
                let (body, given) = Self.pax(Data(records), epoch: epoch)
                if header[156] == UInt8(ascii: "x") { paxSize = given }
                put(&header, 124, 12, Int64(body.count))
                checksum(&header)
                try output.write(contentsOf: Data(header))
                try output.write(contentsOf: body + Data(count: (body.count + 511) / 512 * 512 - body.count))
                continue
            }
            checksum(&header)
            try output.write(contentsOf: Data(header))
            var left = padded
            while left > 0 {
                let chunk = try read(min(left, 1 << 20))
                try output.write(contentsOf: chunk)
                left -= chunk.count
            }
        }
    }

    // an octal (or base-256) number field
    static func number(_ field: ArraySlice<UInt8>) throws -> Int64 {
        if let first = field.first, first & 0x80 != 0 {
            var v: Int64 = Int64(first & 0x7f)
            for b in field.dropFirst() { v = v << 8 | Int64(b) }
            return v
        }
        let text = String(decoding: field.drop { $0 == 0x20 }.prefix { $0 != 0 && $0 != 0x20 }, as: UTF8.self)
        if text.isEmpty { return 0 }
        guard let v = Int64(text, radix: 8) else { throw Failure("invalid tar number") }
        return v
    }
    static func put(_ header: inout [UInt8], _ at: Int, _ width: Int, _ value: Int64) {
        let digits = Array(String(max(0, value), radix: 8).utf8)  // (a time before 1970: 1970, as the layer importer reads it)
        guard digits.count < width else { return }
        let field = [UInt8](repeating: UInt8(ascii: "0"), count: width - 1 - digits.count) + digits + [0]
        header.replaceSubrange(at..<(at + width), with: field)
    }
    static func checksum(_ header: inout [UInt8]) {
        header.replaceSubrange(148..<156, with: [UInt8](repeating: 0x20, count: 8))
        let sum = header.reduce(0) { $0 + Int($1) }
        let digits = Array(String(sum, radix: 8).utf8)
        let field = [UInt8](repeating: UInt8(ascii: "0"), count: max(0, 6 - digits.count)) + digits + [0, 0x20]
        header.replaceSubrange(148..<156, with: field.suffix(8))
    }
    // PAX records ("LEN key=value\n", lengths in bytes, values possibly binary): the time records
    // clamped and their lengths counted anew, the others as they are; and the size record's value
    static func pax(_ data: Data, epoch: Int64) -> (Data, size: Int?) {
        var out = Data()
        var size: Int?
        let bytes = [UInt8](data)
        var at = 0
        while at < bytes.count {
            guard let space = bytes[at...].firstIndex(of: 0x20), let length = Int(String(decoding: bytes[at..<space], as: UTF8.self)),
                length > space - at + 1, at + length <= bytes.count
            else {
                out.append(contentsOf: bytes[at...])  // (not a record: left as it is)
                break
            }
            let record = bytes[at..<(at + length)]
            at += length
            guard let eq = record[(space + 1)...].firstIndex(of: UInt8(ascii: "=")), record.last == 0x0a else {
                out.append(contentsOf: record)
                continue
            }
            let key = String(decoding: record[(space + 1)..<eq], as: UTF8.self)
            let value = String(decoding: record[(eq + 1)..<(record.endIndex - 1)], as: UTF8.self)
            if key == "size" { size = Int(value) }
            guard ["mtime", "atime", "ctime"].contains(key), let t = Double(value), t > Double(epoch) else {
                out.append(contentsOf: record)
                continue
            }
            let body = " \(key)=\(epoch)\n"
            var n = body.utf8.count + 1
            while String(n).utf8.count + body.utf8.count != n { n = String(n).utf8.count + body.utf8.count }
            out += Data((String(n) + body).utf8)
        }
        return (out, size)
    }
}
