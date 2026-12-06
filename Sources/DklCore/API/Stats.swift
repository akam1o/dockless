// GET /containers/{id}/stats: what a container uses, as Docker's cgroup numbers would say it. Every
// process of a container is a thread of its engine, so the engine's own CPU time and memory (its
// footprint, guest memory included) are the container's; its execs' engines are counted too.
import Darwin
import Foundation

extension API {
    struct Usage {
        var cpu: UInt64 = 0, user: UInt64 = 0, system: UInt64 = 0  // ns
        var memory: UInt64 = 0
        var threads = 0
    }

    // a process's CPU time (ns) and footprint
    static func usage(_ pid: pid_t) -> Usage? {
        var ri = rusage_info_v4()
        let r = withUnsafeMutablePointer(to: &ri) { p in
            p.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) { proc_pid_rusage(pid, RUSAGE_INFO_V4, $0) }
        }
        guard r == 0 else { return nil }
        var tb = mach_timebase_info_data_t()
        mach_timebase_info(&tb)
        func ns(_ t: UInt64) -> UInt64 { t &* UInt64(tb.numer) / UInt64(max(1, tb.denom)) }  // mach time units to ns
        var u = Usage()
        u.user = ns(ri.ri_user_time)
        u.system = ns(ri.ri_system_time)
        u.cpu = u.user + u.system
        u.memory = ri.ri_phys_footprint
        var ti = proc_taskinfo()
        if proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, Int32(MemoryLayout<proc_taskinfo>.size)) == Int32(MemoryLayout<proc_taskinfo>.size) { u.threads = Int(ti.pti_threadnum) }
        return u
    }

    // every CPU's time on the Mac (ns), as Linux's system_cpu_usage counts it
    static func systemCPU() -> UInt64 {
        var info = host_cpu_load_info()
        var n = mach_msg_type_number_t(MemoryLayout<host_cpu_load_info>.size / MemoryLayout<integer_t>.size)
        let r = withUnsafeMutablePointer(to: &info) { p in
            p.withMemoryRebound(to: integer_t.self, capacity: Int(n)) { host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, $0, &n) }
        }
        guard r == KERN_SUCCESS else { return 0 }
        let t = info.cpu_ticks
        let ticks = UInt64(t.0) + UInt64(t.1) + UInt64(t.2) + UInt64(t.3)
        return ticks * UInt64(1_000_000_000 / max(1, sysconf(Int32(_SC_CLK_TCK))))
    }

    // a reaped child's CPU time
    static func cpuNS(_ ru: rusage) -> UInt64 {
        UInt64(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1_000_000_000 + UInt64(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1000
    }

    // lock held: the container's engines, its own and its execs'
    static func pids(_ c: Ctr) -> [pid_t] {
        guard c.state == "running", c.pid > 0 else { return [] }
        return [c.pid] + execs.values.filter { $0.ctr == c.id && $0.running && $0.pid > 0 }.map { $0.pid }
    }

    static func sample(_ c: Ctr) -> [String: Any] {
        lock.lock()
        var ps = pids(c)
        let m = c.ms
        if m.probe > 0 { ps.append(m.probe) }
        let done = m.cpu  // probes that ended: their time stays counted
        lock.unlock()
        var u = Usage()
        u.cpu = done
        for p in ps {
            guard let x = usage(p) else { continue }
            u.cpu += x.cpu
            u.user += x.user
            u.system += x.system
            u.memory += x.memory
            u.threads += x.threads
        }
        var ncpu = 1
        var l = MemoryLayout<Int>.size
        sysctlbyname("hw.ncpu", &ncpu, &l, nil, 0)
        var mem: UInt64 = 0
        l = MemoryLayout<UInt64>.size
        sysctlbyname("hw.memsize", &mem, &l, nil, 0)
        return [
            "read": now(),
            "cpu_stats": [
                "cpu_usage": ["total_usage": u.cpu, "usage_in_usermode": u.user, "usage_in_kernelmode": u.system], "system_cpu_usage": systemCPU(), "online_cpus": ncpu,
                "throttling_data": ["periods": 0, "throttled_periods": 0, "throttled_time": 0],
            ],
            "memory_stats": ["usage": u.memory, "limit": mem, "stats": [String: Any]()],
            "pids_stats": ["current": u.threads],
            "networks": ["eth0": ["rx_bytes": 0, "rx_packets": 0, "rx_errors": 0, "rx_dropped": 0, "tx_bytes": 0, "tx_packets": 0, "tx_errors": 0, "tx_dropped": 0]],
            "blkio_stats": ["io_service_bytes_recursive": [Any]()],
        ]
    }

    // one answer (with the sample a second before as precpu, unless one-shot), or one a second while
    // the container runs and the client reads
    static func stats(_ r: Request, _ conn: Conn, _ ref: String) throws -> Bool {
        lock.lock()
        let c: Ctr
        do { c = try mustContainer(ref) } catch {
            lock.unlock()
            throw error
        }
        lock.unlock()
        func answer(_ cur: [String: Any], _ prev: [String: Any]?) -> [String: Any] {
            var a = cur
            a["name"] = "/\(c.name)"
            a["id"] = c.id
            a["preread"] = prev?["read"] ?? "0001-01-01T00:00:00Z"
            a["precpu_stats"] = prev?["cpu_stats"] ?? ["cpu_usage": ["total_usage": 0], "system_cpu_usage": 0, "online_cpus": 0]
            return a
        }
        let stream = r.q("stream").map { $0 == "1" || $0 == "true" } ?? true
        if !stream {
            var prev: [String: Any]?
            if !r.flag("one-shot") {
                prev = sample(c)
                usleep(1_000_000)
            }
            conn.json(200, answer(sample(c), prev))
            return true
        }
        conn.startChunked()
        var prev: [String: Any]?
        while true {
            let cur = sample(c)
            if !conn.sendChunkJSON(answer(cur, prev)) { break }
            prev = cur
            lock.lock()
            let running = c.state == "running" && containers[c.id] != nil
            lock.unlock()
            if !running || conn.closed { break }
            var p = pollfd(fd: conn.fd, events: Int16(POLLIN), revents: 0)
            if poll(&p, 1, 1000) > 0 {  // the client went (it sends nothing else)
                var b = [UInt8](repeating: 0, count: 64)
                if read(conn.fd, &b, b.count) <= 0 { break }
            }
        }
        conn.drain()
        conn.endChunked()
        return false
    }
}
