import Darwin
import Foundation

extension API {
    // A monitor's attach, relayed: its frames to the client (as they are, or their payload alone for a
    // terminal's raw stream), and the client's input to it (its end ending the input). It owns fd and
    // closes it; a client that cannot be written to ends it. (A client without input half-closes its
    // end, which a unix socket shows as it shows one that has gone: only a write tells them apart.)
    static func relay(_ conn: Conn, monitor fd: Int32, raw: Bool, input: Bool) {
        let m = Conn(fd)
        let g = DispatchGroup()
        if input {
            let first = conn.takeBuffered()
            g.enter()
            Thread.detachNewThread {
                if !first.isEmpty { m.write(Data(first)) }
                var b = [UInt8](repeating: 0, count: 32768)
                while true {
                    let n = read(conn.fd, &b, b.count)
                    if n < 0 && errno == EINTR { continue }
                    if n <= 0 || !m.write(Data(b[0..<n])) { break }
                }
                shutdown(fd, SHUT_WR)
                g.leave()
            }
        }
        var buf = [UInt8](repeating: 0, count: 32768)
        var pending = [UInt8]()
        loop: while true {
            let n = read(fd, &buf, buf.count)
            if n < 0 && errno == EINTR { continue }
            if n <= 0 { break }
            if !raw {
                if !conn.write(Data(buf[0..<n])) { break }
                continue
            }
            pending += buf[0..<n]
            while pending.count >= 8 {
                let len = Int(pending[4..<8].reduce(UInt32(0)) { $0 << 8 | UInt32($1) })
                guard pending.count >= 8 + len else { break }
                if !conn.write(Data(pending[8..<(8 + len)])) { break loop }
                pending.removeFirst(8 + len)
            }
        }
        shutdown(conn.fd, SHUT_RDWR)  // the client's end: the input thread stops too
        shutdown(fd, SHUT_RDWR)
        if input { g.wait() }
    }
    // a monitor's socket, waited for (it is made just after the monitor starts)
    static func socketWait(_ socket: String, while cond: () -> Bool) -> Int32? {
        while cond() {
            if let fd = connect(socket) { return fd }
            usleep(20_000)
        }
        return nil
    }

    // POST /containers/{id}/attach: the connection becomes the container's stdio until the run ends
    // (a container not started yet: the next run, which waits for it)
    static func attach(_ r: Request, _ conn: Conn, _ ref: String) throws -> Bool {
        lock.lock()
        let c: Ctr
        do { c = try mustContainer(ref) } catch {
            lock.unlock()
            throw error
        }
        let live = c.state == "running"
        let counted = !live && r.flag("stream")
        if counted { c.pendingAttach += 1 }
        let epoch = c.startEpoch
        let failures = c.startFailures
        lock.unlock()
        conn.hijack(r, multiplexed: !c.tty)
        let cmd = "attach \(r.flag("stdout") ? 1 : 0) \(r.flag("stderr") ? 1 : 0) \(r.flag("stdin") ? 1 : 0) \(r.flag("logs") ? 1 : 0) \(r.flag("stream") ? 1 : 0)\n"
        var fd: Int32?
        if live || !r.flag("stream") {
            fd = connect(c.socket)
        } else {
            // until a monitor is there (the start's, which waits for this attach), as long as it takes
            // (or until a start fails)
            fd = socketWait(c.socket) {
                lock.lock()
                defer { lock.unlock() }
                return containers[c.id] != nil && !conn.closed && c.startFailures == failures
            }
            lock.lock()
            if counted && c.startEpoch == epoch && c.pendingAttach > 0 { c.pendingAttach -= 1 }  // no start took it: not the next one's
            lock.unlock()
        }
        if let fd {
            _ = cmd.withCString { write(fd, $0, strlen($0)) }
            relay(conn, monitor: fd, raw: c.tty, input: r.flag("stdin"))
        } else if r.flag("logs") {  // no monitor: what the log holds, a piece at a time
            eachLogRecord(c.log) { s, _, d in !(s == 1 ? r.flag("stdout") : r.flag("stderr")) || conn.write(c.tty ? d : Conn.frame(s, d)) }
        }
        shutdown(conn.fd, SHUT_RDWR)
        return false
    }
}
