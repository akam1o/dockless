import Darwin
import Foundation

extension API {
    // ---- the log: records of [stream][8-byte time in ns][4-byte length][bytes], big-endian
    static func appendLog(_ path: String, _ stream: UInt8, _ d: Data) {
        var rec = Data([stream])
        withUnsafeBytes(of: UInt64(Date().timeIntervalSince1970 * 1e9).bigEndian) { rec += $0 }
        withUnsafeBytes(of: UInt32(d.count).bigEndian) { rec += $0 }
        rec += d
        let fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0o600)
        guard fd >= 0 else { return }
        rec.withUnsafeBytes { _ = write(fd, $0.baseAddress!, $0.count) }
        close(fd)
    }
    // the log's whole records from offset on, read a piece at a time (4 MB, or a record's length if more),
    // each to visit (false: stop there), none at or past `to`; the offset past the last one visited
    @discardableResult
    static func eachLogRecord(_ path: String, from: UInt64 = 0, to: UInt64 = .max, visit: (UInt8, UInt64, Data) -> Bool) -> UInt64 {
        let fd = open(path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { return from }
        defer { close(fd) }
        var off = from
        var buf = [UInt8]()
        var want = 4 << 20
        while true {
            var piece = [UInt8](repeating: 0, count: want)
            let n = piece.withUnsafeMutableBytes { pread(fd, $0.baseAddress, want, off_t(off) + off_t(buf.count)) }
            if n <= 0 { return off }
            buf += piece[0..<n]
            var i = 0
            while i + 13 <= buf.count {
                if off + UInt64(i) >= to { return off + UInt64(i) }
                let ns = buf[(i + 1)..<(i + 9)].reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
                let len = Int(buf[(i + 9)..<(i + 13)].reduce(UInt32(0)) { $0 << 8 | UInt32($1) })
                guard i + 13 + len <= buf.count else {
                    want = max(4 << 20, 13 + len - (buf.count - i))  // (a record longer than a piece: read whole)
                    break
                }
                if !visit(buf[i], ns, Data(buf[(i + 13)..<(i + 13 + len)])) { return off + UInt64(i + 13 + len) }
                i += 13 + len
            }
            off += UInt64(i)
            buf.removeFirst(i)
            if n < piece.count && buf.isEmpty { return off }
        }
    }

    // where d's newlines are (its own indices)
    static func newlines(_ d: Data) -> [Data.Index] {
        var out: [Data.Index] = []
        d.withUnsafeBytes { (b: UnsafeRawBufferPointer) in
            guard let base = b.baseAddress else { return }
            var p = base
            let end = base + b.count
            while p < end, let q = memchr(p, 10, end - p) {
                out.append(d.startIndex + (UnsafeRawPointer(q) - base))
                p = UnsafeRawPointer(q) + 1
            }
        }
        return out
    }
    // GET /containers/{id}/logs: what the log holds (the last `tail` lines, those after `since`), and
    // with follow what comes until the container ends (the log is followed as it grows)
    static func logs(_ r: Request, _ conn: Conn, _ ref: String) throws -> Bool {
        lock.lock()
        let c: Ctr
        do { c = try mustContainer(ref) } catch {
            lock.unlock()
            throw error
        }
        lock.unlock()
        let wantOut = r.flag("stdout")
        let wantErr = r.flag("stderr")
        let ts = r.flag("timestamps")
        let mux = !c.tty
        let since = Double(r.q("since") ?? "") ?? 0
        let until = Double(r.q("until") ?? "") ?? 0
        // the log's lines (each with the time of the record it began in), read from the file a piece at a time:
        // nothing held but the lines not ended yet. Only a record's own bytes looked at, and a line not ended
        // yet grown in place: a long one (output with no newline, megabytes of it) costs its length, not its
        // length squared. Those not ended at the log's end come last, oldest first. The offset read to
        func eachLine(to: UInt64 = .max, _ visit: (UInt8, UInt64, Data) -> Bool) -> UInt64 {
            var partial: [UInt8: (UInt64, Data)] = [:]  // per stream: a line not ended yet (a pipe read is not a line)
            var going = true
            let end = eachLogRecord(c.log, to: to) { s, ns, d in
                guard s == 1 ? wantOut : wantErr else { return true }
                let t = Double(ns) / 1e9
                if (since > 0 && t < since) || (until > 0 && t > until) { return true }
                var start = d.startIndex
                for i in Self.newlines(d) {  // (memchr: a byte at a time is slow on a large log)
                    if let p = partial.removeValue(forKey: s) {
                        var line = p.1
                        line.append(d[start...i])
                        going = visit(s, p.0, line)
                    } else {
                        going = visit(s, ns, d[start...i])
                    }
                    if !going { return false }
                    start = i + 1
                }
                if start < d.endIndex {
                    if partial[s] == nil { partial[s] = (ns, Data()) }
                    partial[s]!.1.append(d[start...])
                }
                return true
            }
            for (s, p) in partial.sorted(by: { $0.value.0 < $1.value.0 }) where going { going = visit(s, p.0, p.1) }
            return end
        }
        // --tail: the lines counted first, then all but the last n skipped; the lines sent those counted
        // (what the log gained in between left to follow, as Docker's tail is the log's end when asked)
        var skip = 0
        var counted = UInt64.max
        if let t = r.q("tail"), t != "all", let n = Int(t) {
            var total = 0
            counted = eachLine { _, _, _ in
                total += 1
                return true
            }
            skip = max(0, total - max(0, n))
        }
        conn.startChunked(type: mux ? "application/vnd.docker.multiplexed-stream" : "application/vnd.docker.raw-stream")
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        func stamp(_ ns: UInt64) -> Data { Data((f.string(from: Date(timeIntervalSince1970: Double(ns) / 1e9)) + " ").utf8) }
        // frames gathered into a chunk of 1 MB or so: one send for many lines (a slow reader waited for, not dropped)
        var out = Data()
        func flush() -> Bool {
            defer { out.removeAll(keepingCapacity: true) }
            return out.isEmpty || conn.sendChunk(out, slow: .wait)
        }
        func send(_ s: UInt8, _ ns: UInt64, _ d: Data) -> Bool {
            let body = ts ? stamp(ns) + d : d
            out.append(mux ? Conn.frame(s, body) : body)
            return out.count < 1 << 20 || flush()
        }
        var n = 0
        var offset = eachLine(to: counted) { s, ns, d in
            n += 1
            return n <= skip || send(s, ns, d)
        }
        _ = flush()
        if r.flag("follow") {
            var ended = false
            while !conn.closed {
                let st = c.ms.state
                offset = eachLogRecord(c.log, from: offset) { s, ns, d in !(s == 1 ? wantOut : wantErr) || send(s, ns, d) }
                if !flush() { break }
                lock.lock()
                let gone = containers[c.id] == nil
                lock.unlock()
                if ended || gone { break }
                ended = st != "running" && st != "restarting"  // once more, for what came last
                if !ended { usleep(100_000) }
            }
        }
        conn.drain()
        conn.endChunked()
        return false
    }
}
