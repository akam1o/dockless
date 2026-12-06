// Sockets through sys_dispatch (sys/socket.c, sys/net.c): Linux addresses and messages, SCM_RIGHTS,
// AF_UNIX paths inside the root, the netlink answers, and the virtual network's registry.
import CDockless
import Foundation
import Testing

/// Linux socket addresses and message headers, built in a box's memory
extension Box {
    func sin(_ ip: String, _ port: UInt16) -> UInt64 {
        let p = buf(16)
        p.storeBytes(of: UInt16(2), as: UInt16.self)
        p.storeBytes(of: port.bigEndian, toByteOffset: 2, as: UInt16.self)
        var a = in_addr()
        inet_pton(AF_INET, ip, &a)
        p.storeBytes(of: a.s_addr, toByteOffset: 4, as: UInt32.self)
        return addr(p)
    }

    func sin6(_ ip: String, _ port: UInt16) -> UInt64 {
        let p = buf(28)
        p.storeBytes(of: UInt16(10), as: UInt16.self)
        p.storeBytes(of: port.bigEndian, toByteOffset: 2, as: UInt16.self)
        inet_pton(AF_INET6, ip, p + 8)
        return addr(p)
    }

    func sun(_ path: String) -> UInt64 {
        let p = buf(110)
        p.storeBytes(of: UInt16(1), as: UInt16.self)
        _ = path.withCString { strcpy((p + 2).assumingMemoryBound(to: CChar.self), $0) }
        return addr(p)
    }

    func u32(_ v: UInt32) -> UInt64 {
        let p = buf(4)
        p.storeBytes(of: v, as: UInt32.self)
        return addr(p)
    }

    /// a struct msghdr (Linux's layout) over one buffer, with room for a name and control data
    func msghdr(_ data: UnsafeMutableRawPointer, _ len: Int, name: Int = 0, control: Int = 0) -> UnsafeMutableRawPointer {
        let m = buf(64)
        let iov = buf(16)
        iov.storeBytes(of: addr(data), as: UInt64.self)
        iov.storeBytes(of: UInt64(len), toByteOffset: 8, as: UInt64.self)
        if name > 0 {
            m.storeBytes(of: addr(buf(name)), as: UInt64.self)
            m.storeBytes(of: UInt32(name), toByteOffset: 8, as: UInt32.self)
        }
        m.storeBytes(of: addr(iov), toByteOffset: 16, as: UInt64.self)
        m.storeBytes(of: UInt64(1), toByteOffset: 24, as: UInt64.self)
        if control > 0 {
            m.storeBytes(of: addr(buf(control)), toByteOffset: 32, as: UInt64.self)
            m.storeBytes(of: UInt64(control), toByteOffset: 40, as: UInt64.self)
        }
        return m
    }
}

/// the port of a socket as the host has it bound
private func hostPort(_ fd: Int32) -> UInt16 {
    var ss = sockaddr_storage()
    var l = socklen_t(MemoryLayout<sockaddr_storage>.size)
    withUnsafeMutablePointer(to: &ss) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { _ = getsockname(fd, $0, &l) } }
    return withUnsafeBytes(of: &ss) { UInt16(bigEndian: $0.load(fromByteOffset: 2, as: UInt16.self)) }
}

/// a loopback port nothing listens on right now
private func freePort() -> UInt16 {
    let s = socket(AF_INET, SOCK_STREAM, 0)
    var a = sockaddr_in(sin_len: 16, sin_family: sa_family_t(AF_INET), sin_port: 0, sin_addr: in_addr(s_addr: UInt32(0x7f00_0001).bigEndian), sin_zero: (0, 0, 0, 0, 0, 0, 0, 0))
    withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { _ = bind(s, $0, 16) } }
    let p = hostPort(s)
    close(s)
    return p
}

private func port(_ sa: UnsafeRawPointer) -> UInt16 { UInt16(bigEndian: sa.load(fromByteOffset: 2, as: UInt16.self)) }

private func socketFd(_ family: UInt64, _ type: UInt64) -> Int32 { Int32(truncatingIfNeeded: sys(198, family, type, 0)) }

extension Engine {
    @Suite struct SocketTests {
        @Test func pairsMessagesAndOptions() {
            let b = Box()
            let sv = b.buf(8)
            #expect(sys(199, 1, 1 | 0o2000000 | 0o4000, 0, addr(sv)) == 0)
            let (x, y) = (sv.load(as: Int32.self), sv.load(fromByteOffset: 4, as: Int32.self))
            defer {
                sys_close(x)
                sys_close(y)
            }
            #expect(fcntl(x, F_GETFD) & FD_CLOEXEC != 0)
            #expect(fcntl(y, F_GETFL) & O_NONBLOCK != 0)
            #expect(sys(206, reg(x), b.c("ping"), 4, 0, 0, 0) == 4)
            let got = b.buf(16)
            #expect(sys(207, reg(y), addr(got), 16, 0x40, 0, 0) == 4)  // MSG_DONTWAIT
            #expect(cstring(got, 4) == "ping")
            #expect(sys(207, reg(y), addr(got), 16, 0x40, 0, 0) == -11)
            let v = b.buf(4)
            let l = b.u32(4)
            #expect(sys(209, reg(x), 1, 3, addr(v), l) == 0)  // SO_TYPE
            #expect(v.load(as: Int32.self) == 1)  // SOCK_STREAM
            #expect(sys(209, reg(x), 1, 4, addr(v), l) == 0)  // SO_ERROR
            #expect(v.load(as: Int32.self) == 0)
            #expect(sys(208, reg(x), 1, 99, addr(v), 4) == 0)  // unknown: accepted and ignored
            #expect(sys(209, reg(x), 1, 99, addr(v), l) == -92)  // ENOPROTOOPT
            v.storeBytes(of: Int32(65536), as: Int32.self)
            #expect(sys(208, reg(x), 1, 7, addr(v), 4) == 0)  // SO_SNDBUF
            #expect(sys(210, reg(x), 1) == 0)  // shutdown SHUT_WR
            #expect(sys(207, reg(y), addr(got), 16, 0, 0, 0) == 0)  // the end
        }

        @Test func rightsTravelAsGuestNumbers() {
            let b = Box()
            let sv = b.buf(8)
            #expect(sys(199, 1, 2, 0, addr(sv)) == 0)  // SOCK_DGRAM
            let (x, y) = (sv.load(as: Int32.self), sv.load(fromByteOffset: 4, as: Int32.self))
            defer {
                sys_close(x)
                sys_close(y)
            }
            let (r, w) = pipePair()
            defer { close(w) }
            let data = b.buf(8)
            data.storeBytes(of: UInt8(ascii: "!"), as: UInt8.self)
            let m = b.msghdr(data, 1, control: 24)
            let cm = UnsafeMutableRawPointer(bitPattern: UInt(m.load(fromByteOffset: 32, as: UInt64.self)))!
            cm.storeBytes(of: UInt64(20), as: UInt64.self)  // cmsg_len
            cm.storeBytes(of: Int32(1), toByteOffset: 8, as: Int32.self)  // SOL_SOCKET
            cm.storeBytes(of: Int32(1), toByteOffset: 12, as: Int32.self)  // SCM_RIGHTS
            cm.storeBytes(of: r, toByteOffset: 16, as: Int32.self)
            #expect(sys(211, reg(x), addr(m), 0) == 1)
            close(r)
            let rm = b.msghdr(b.buf(8), 8, control: 64)
            #expect(sys(212, reg(y), addr(rm), 0) == 1)
            #expect(rm.load(fromByteOffset: 40, as: UInt64.self) == 24)  // controllen: one record, aligned
            let rc = UnsafeMutableRawPointer(bitPattern: UInt(rm.load(fromByteOffset: 32, as: UInt64.self)))!
            #expect(rc.load(as: UInt64.self) == 20)
            #expect(rc.load(fromByteOffset: 8, as: Int32.self) == 1)
            let passed = rc.load(fromByteOffset: 16, as: Int32.self)
            _ = write(w, "z", 1)
            var c: UInt8 = 0
            #expect(read(passed, &c, 1) == 1 && c == UInt8(ascii: "z"))
            close(passed)
            // no room for the descriptor: it is closed, and the message says so
            let (r2, w2) = pipePair()
            cm.storeBytes(of: r2, toByteOffset: 16, as: Int32.self)
            #expect(sys(211, reg(x), addr(m), 0) == 1)
            close(r2)
            close(w2)
            let small = b.msghdr(b.buf(8), 8, control: 8)
            #expect(sys(212, reg(y), addr(small), 0) == 1)
            #expect(small.load(fromByteOffset: 48, as: Int32.self) & 0x8 != 0)  // MSG_CTRUNC
            #expect(small.load(fromByteOffset: 40, as: UInt64.self) == 0)
            // a control record longer than what was handed over
            cm.storeBytes(of: UInt64(200), as: UInt64.self)
            #expect(sys(211, reg(x), addr(m), 0) == -22)
            m.storeBytes(of: UInt64(2000), toByteOffset: 24, as: UInt64.self)  // iovlen past IOV_MAX
            #expect(sys(211, reg(x), addr(m), 0) == -22)
        }

        @Test func sendmmsgSendsEach() {
            let b = Box()
            let sv = b.buf(8)
            #expect(sys(199, 1, 2, 0, addr(sv)) == 0)  // SOCK_DGRAM
            let (x, y) = (sv.load(as: Int32.self), sv.load(fromByteOffset: 4, as: Int32.self))
            defer {
                sys_close(x)
                sys_close(y)
            }
            let vec = b.buf(128)
            for k in 0..<2 {
                let d = b.buf(8)
                d.storeBytes(of: UInt8(65 + k), as: UInt8.self)
                (vec + 64 * k).copyMemory(from: b.msghdr(d, k + 1), byteCount: 56)
            }
            #expect(sys(269, reg(x), addr(vec), 2, 0) == 2)
            #expect(vec.load(fromByteOffset: 56, as: UInt32.self) == 1)
            #expect(vec.load(fromByteOffset: 64 + 56, as: UInt32.self) == 2)
            let got = b.buf(8)
            #expect(sys(207, reg(y), addr(got), 8, 0, 0, 0) == 1)
            #expect(sys(207, reg(y), addr(got), 8, 0, 0, 0) == 2)
            #expect(sys(269, 9999, addr(vec), 1, 0) == -9)
        }

        @Test func unixSocketsLiveInTheRoot() {
            let b = Box()
            let s = socketFd(1, 1)
            #expect(sys(200, reg(s), b.sun("/sock"), 110) == 0)
            var st = stat()
            #expect(lstat(b.host("/sock"), &st) == 0 && st.st_mode & S_IFMT == S_IFSOCK)
            #expect(sys(201, reg(s), 4) == 0)
            let c = socketFd(1, 1)
            #expect(sys(203, reg(c), b.sun("/sock"), 110) == 0)
            let a = Int32(sys(242, reg(s), 0, 0, 0o2000000 | 0o4000))  // accept4
            #expect(a >= 0)
            #expect(fcntl(a, F_GETFD) & FD_CLOEXEC != 0)
            #expect(fcntl(a, F_GETFL) & O_NONBLOCK != 0)
            b.link("/l1", to: "/l2")
            b.link("/l2", to: "/l1")
            let d = socketFd(1, 1)
            let loop = b.sun("/l1/sock")
            #expect(onTaskStack { sys(200, reg(d), loop, 110) } == -40)  // resolving failed: nothing bound
            #expect(sys(200, reg(d), b.sun("/missing/sock"), 110) == -2)
            // a host path too long for sun_path: refused, rather than bound under a shorter name
            #expect(sys(200, reg(d), b.sun("/" + String(repeating: "s", count: 100)), 110) == -36)
            for fd in [s, c, a, d] { sys_close(fd) }
        }

        @Test func withoutANetworkListeningStaysOnLoopback() {
            let b = Box()
            let s = socketFd(2, 1)
            let p = freePort()
            #expect(sys(200, reg(s), b.sin("0.0.0.0", p), 16) == 0)
            var ss = sockaddr_in()
            var l = socklen_t(16)
            withUnsafeMutablePointer(to: &ss) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { _ = getsockname(s, $0, &l) } }
            #expect(ss.sin_addr.s_addr == UInt32(0x7f00_0001).bigEndian)
            #expect(sys(201, reg(s), 4) == 0)
            let c = socketFd(2, 1 | 0o2000000)
            #expect(sys(203, reg(c), b.sin("127.0.0.1", p), 16) == 0)
            let peer = b.buf(16)
            let pl = b.u32(16)
            let a = Int32(sys(202, reg(s), addr(peer), pl))
            #expect(a >= 0)
            #expect(peer.load(as: UInt16.self) == 2)
            let name = b.buf(16)
            #expect(sys(205, reg(a), addr(name), pl) == 0)  // getpeername
            #expect(port(name) == hostPort(c))
            let v = b.buf(8)
            v.storeBytes(of: Int32(1), as: Int32.self)
            #expect(sys(208, reg(c), 6, 1, addr(v), 4) == 0)  // TCP_NODELAY
            #expect(sys(209, reg(c), 6, 1, addr(v), b.u32(4)) == 0)
            #expect(v.load(as: Int32.self) != 0)
            #expect(sys(208, reg(c), 6, 3, addr(v), 4) == 0)  // TCP_CORK: ignored
            // the same on IPv6: [::] becomes [::1]
            let s6 = socketFd(10, 1)
            #expect(sys(200, reg(s6), b.sin6("::", freePort()), 28) == 0)
            var s6a = sockaddr_in6()
            var l6 = socklen_t(28)
            withUnsafeMutablePointer(to: &s6a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { _ = getsockname(s6, $0, &l6) } }
            #expect(s6a.sin6_addr.__u6_addr.__u6_addr8.15 == 1)
            // a datagram to itself, with the sender's address
            let u = socketFd(2, 2)
            #expect(sys(200, reg(u), b.sin("127.0.0.1", 0), 16) == 0)
            #expect(sys(206, reg(u), b.c("dg"), 2, 0, b.sin("127.0.0.1", hostPort(u)), 16) == 2)
            let from = b.buf(16)
            #expect(sys(207, reg(u), addr(b.buf(8)), 8, 0, addr(from), b.u32(16)) == 2)
            #expect(port(from) == hostPort(u))
            let rm = b.msghdr(b.buf(8), 8, name: 16)
            #expect(sys(206, reg(u), b.c("m"), 1, 0, b.sin("127.0.0.1", hostPort(u)), 16) == 1)
            #expect(sys(212, reg(u), addr(rm), 0) == 1)
            #expect(rm.load(fromByteOffset: 8, as: UInt32.self) == 16)
            let sm = b.msghdr(b.buf(8), 1, name: 16)
            UnsafeMutableRawPointer(bitPattern: UInt(sm.load(as: UInt64.self)))!.copyMemory(
                from: UnsafeRawPointer(bitPattern: UInt(b.sin("127.0.0.1", hostPort(u))))!, byteCount: 16)
            #expect(sys(211, reg(u), addr(sm), 0) == 1)
            for fd in [s, c, a, s6, u] { sys_close(fd) }
        }

        @Test func netlinkAnswersForLoAndEth0() {
            let b = Box()
            #expect(sys(198, 16, 3, 9) == -93)  // only NETLINK_ROUTE
            let nl = socketFd(16, 3 | 0o2000000 | 0o4000)
            #expect(nl >= 0)
            defer { sys_close(nl) }
            #expect(sys(200, reg(nl), b.sin("0.0.0.0", 0), 12) == 0)  // bind and connect: nothing to do
            #expect(sys(203, reg(nl), b.sin("0.0.0.0", 0), 12) == 0)
            let sa = b.buf(12)
            let sl = b.u32(12)
            #expect(sys(204, reg(nl), addr(sa), sl) == 0)
            #expect(sa.load(as: UInt16.self) == 16 && sa.load(fromByteOffset: 4, as: UInt32.self) == UInt32(getpid()))
            #expect(sys(205, reg(nl), addr(sa), sl) == 0)
            #expect(sa.load(fromByteOffset: 4, as: UInt32.self) == 0)
            func ask(_ type: UInt16) -> [(UInt16, [UInt8])] {
                let req = b.buf(20)
                req.storeBytes(of: UInt32(20), as: UInt32.self)
                req.storeBytes(of: type, toByteOffset: 4, as: UInt16.self)
                req.storeBytes(of: UInt32(7), toByteOffset: 8, as: UInt32.self)
                #expect(sys(206, reg(nl), addr(req), 20, 0, 0, 0) == 20)
                let out = b.buf(4096)
                let from = b.buf(12)
                let n = Int(sys(207, reg(nl), addr(out), 4096, 0, addr(from), b.u32(12)))
                #expect(from.load(as: UInt16.self) == 16)
                var msgs: [(UInt16, [UInt8])] = []
                var off = 0
                while off + 16 <= n {
                    let len = Int(out.load(fromByteOffset: off, as: UInt32.self))
                    #expect(out.load(fromByteOffset: off + 8, as: UInt32.self) == 7)  // the request's sequence
                    msgs.append((out.load(fromByteOffset: off + 4, as: UInt16.self), Array(UnsafeRawBufferPointer(start: out + off + 16, count: len - 16))))
                    off += (len + 3) & ~3
                }
                return msgs
            }
            let links = ask(18)  // RTM_GETLINK, no network: lo alone
            #expect(links.map { $0.0 } == [16, 3])
            #expect(String(decoding: links[0].1[20..<22], as: UTF8.self) == "lo")
            let net = b.base + "/net"
            mkdir(net, 0o755)
            sys_net_config(net, "10.89.0.5", nil, 0)
            #expect(ask(18).map { $0.0 } == [16, 16, 3])
            let addrs = ask(22)  // RTM_GETADDR
            #expect(addrs.map { $0.0 } == [20, 20, 3])
            #expect(Array(addrs[1].1[12..<16]) == [10, 89, 0, 5])
            #expect(ask(99).map { $0.0 } == [3])  // anything else: done at once
            // sendmsg and recvmsg say the same
            let req = b.buf(20)
            req.storeBytes(of: UInt32(20), as: UInt32.self)
            req.storeBytes(of: UInt16(18), toByteOffset: 4, as: UInt16.self)
            #expect(sys(211, reg(nl), addr(b.msghdr(req, 20)), 0) == 20)
            let rm = b.msghdr(b.buf(4096), 4096, name: 12)
            #expect(sys(212, reg(nl), addr(rm), 0) > 16)
            #expect(rm.load(fromByteOffset: 8, as: UInt32.self) == 12)
        }

        @Test func theVirtualNetworkRegistersAndTranslates() throws {
            let b = Box()
            let net = b.base + "/net"
            mkdir(net, 0o755)
            let pub = freePort()
            var publish: [UnsafeMutablePointer<CChar>?] = [strdup("8080:\(pub)"), strdup("9000")]
            sys_net_config(net, "10.89.0.5", &publish, 2)
            for p in publish { free(p) }
            #expect(String(cString: sys_net_dir()) == net)
            #expect(sys_net_hosts("../x") == -22)
            #expect(sys_net_hosts(".hidden") == -22)
            #expect(sys_net_hosts("") == -22)
            #expect(sys_net_hosts("hosts-web") == 0)
            #expect(b.resolve("/etc/hosts") == (0, net + "/hosts-web"))
            // a listener on a guest port: a free loopback port, recorded
            let s = socketFd(2, 1)
            #expect(sys(200, reg(s), b.sin("0.0.0.0", 80), 16) == 0)
            #expect(sys(201, reg(s), 4) == 0)
            let actual = hostPort(s)
            #expect(b.text(net + "/ports/tcp-10.89.0.5-80") == "\(actual)\n")
            #expect(b.text(net + "/rev/tcp-\(actual)") == "0 80\n")
            let name = b.buf(16)
            #expect(sys(204, reg(s), addr(name), b.u32(16)) == 0)
            #expect(port(name) == 80)  // the guest's own view
            // reached by the container's address, or by loopback
            let c = socketFd(2, 1)
            #expect(sys(203, reg(c), b.sin("10.89.0.5", 80), 16) == 0)
            #expect(sys(205, reg(c), addr(name), b.u32(16)) == 0)
            #expect(port(name) == 80)
            let c2 = socketFd(2, 1)
            #expect(sys(203, reg(c2), b.sin("127.0.0.1", 80), 16) == 0)
            #expect(sys(203, reg(socketFd(2, 1)), b.sin("10.89.0.5", 81), 16) == -111)  // nothing there: ECONNREFUSED
            // a published port is the host port asked for
            let p = socketFd(2, 1)
            #expect(sys(200, reg(p), b.sin("0.0.0.0", 8080), 16) == 0)
            #expect(hostPort(p) == pub)
            // taken already (by the other family's socket, say): a free one instead
            let q = socketFd(2, 1)
            #expect(sys(200, reg(q), b.sin("10.89.0.5", 8080), 16) == 0)
            #expect(hostPort(q) != pub)
            #expect(sys(200, reg(socketFd(2, 1)), b.sin("10.89.0.9", 1), 16) == -99)  // another's address
            // a client's wildcard socket stays as it is
            let w = socketFd(2, 2)
            #expect(sys(200, reg(w), b.sin("0.0.0.0", 0), 16) == 0)
            // destinations
            func dest(_ ip: String, _ port: UInt16, udp: Bool = false) -> (Int32, String, UInt16) {
                let fd = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0)
                defer { close(fd) }
                var ss = sockaddr_storage()
                var a = in_addr()
                inet_pton(AF_INET, ip, &a)
                withUnsafeMutableBytes(of: &ss) {
                    $0.storeBytes(of: UInt8(16), as: UInt8.self)
                    $0.storeBytes(of: UInt8(AF_INET), toByteOffset: 1, as: UInt8.self)
                    $0.storeBytes(of: port.bigEndian, toByteOffset: 2, as: UInt16.self)
                    $0.storeBytes(of: a.s_addr, toByteOffset: 4, as: UInt32.self)
                }
                let r = net_dest(fd, &ss)
                net_view(fd, &ss)  // (a host address the registry does not know stays)
                var out = [CChar](repeating: 0, count: 32)
                let ip = withUnsafeBytes(of: &ss) { raw -> String in
                    var x = in_addr(s_addr: raw.load(fromByteOffset: 4, as: UInt32.self))
                    inet_ntop(AF_INET, &x, &out, 32)
                    return str(out)
                }
                return (r, ip, withUnsafeBytes(of: &ss) { UInt16(bigEndian: $0.load(fromByteOffset: 2, as: UInt16.self)) })
            }
            #expect(dest("10.89.255.254", 5000) == (0, "127.0.0.1", 5000))  // the Mac
            #expect(dest("8.8.8.8", 53) == (0, "8.8.8.8", 53))  // the outside world
            #expect(dest("10.89.0.7", 53, udp: true) == (0, "10.89.0.7", 53))  // UDP: sent, nobody hears
            #expect(dest("10.89.0.5", 80).0 == 0)
            for fd in [s, c, c2, p, q, w] { sys_close(fd) }
        }

        @Test func theVirtualNetworkOnIPv6() {
            let b = Box()
            let net = b.base + "/net"
            mkdir(net, 0o755)
            sys_net_config(net, "10.89.0.5", nil, 0)
            let s = socketFd(10, 1)
            #expect(sys(200, reg(s), b.sin6("::", 82), 28) == 0)
            #expect(sys(201, reg(s), 4) == 0)
            #expect(b.text(net + "/ports/tcp-10.89.0.5-82") == "\(hostPort(s))\n")
            let name = b.buf(28)
            #expect(sys(204, reg(s), addr(name), b.u32(28)) == 0)
            #expect(name.load(as: UInt16.self) == 10)
            #expect(port(name) == 82)
            let c = socketFd(10, 1)
            #expect(sys(203, reg(c), b.sin6("::1", 82), 28) == 0)
            let c4 = socketFd(10, 1)
            #expect(sys(203, reg(c4), b.sin6("::ffff:10.89.0.5", 82), 28) == 0)
            #expect(sys(203, reg(socketFd(10, 1)), b.sin6("::1", 83), 28) == -111)
            #expect(sys(200, reg(socketFd(10, 1)), b.sin6("2001:db8::1", 83), 28) == -99)
            let w = socketFd(10, 2)
            #expect(sys(200, reg(w), b.sin6("::", 0), 28) == 0)  // a client's socket
            func dest(_ ip: String) -> (Int32, String) {
                let fd = socket(AF_INET6, SOCK_STREAM, 0)
                defer { close(fd) }
                var ss = sockaddr_storage()
                withUnsafeMutableBytes(of: &ss) {
                    $0.storeBytes(of: UInt8(28), as: UInt8.self)
                    $0.storeBytes(of: UInt8(AF_INET6), toByteOffset: 1, as: UInt8.self)
                    $0.storeBytes(of: UInt16(80).bigEndian, toByteOffset: 2, as: UInt16.self)
                    inet_pton(AF_INET6, ip, $0.baseAddress! + 8)
                }
                let r = net_dest(fd, &ss)
                var out = [CChar](repeating: 0, count: 64)
                withUnsafeBytes(of: &ss) { _ = inet_ntop(AF_INET6, $0.baseAddress! + 8, &out, 64) }
                return (r, str(out))
            }
            #expect(dest("::ffff:10.89.255.254") == (0, "::ffff:127.0.0.1"))  // the Mac
            #expect(dest("2001:db8::1") == (0, "2001:db8::1"))
            #expect(dest("::ffff:10.89.0.9") == (-111, "::ffff:10.89.0.9"))
            for fd in [s, c, c4, w] { sys_close(fd) }
        }
    }
}
