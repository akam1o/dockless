// Numbers and layouts between Linux and Darwin: errnos, open and message flags, devices, socket
// options and addresses, and termios (vm/tty.c). None of it touches the engine's globals.
import CDockless
import Darwin
import Testing

private let vdisable: UInt8 = 0xff  // _POSIX_VDISABLE
private func makedev(_ major: Int32, _ minor: Int32) -> dev_t { (major << 24) | minor }  // (a macro in C)

@Suite struct ErrnoTests {
    @Test func theFirst34AreTheSame() {
        for e in 0...34 { #expect(lerr(Int32(e)) == Int32(e)) }
    }

    @Test func theRestAreLinuxNumbers() {
        let pairs: [(Int32, Int32)] = [
            (EAGAIN, 11), (EINPROGRESS, 115), (EALREADY, 114), (ENOTSOCK, 88), (EDESTADDRREQ, 89), (EMSGSIZE, 90), (EPROTOTYPE, 91),
            (ENOPROTOOPT, 92), (EPROTONOSUPPORT, 93), (ESOCKTNOSUPPORT, 94), (ENOTSUP, 95), (EPFNOSUPPORT, 96), (EAFNOSUPPORT, 97),
            (EADDRINUSE, 98), (EADDRNOTAVAIL, 99), (ENETDOWN, 100), (ENETUNREACH, 101), (ENETRESET, 102), (ECONNABORTED, 103),
            (ECONNRESET, 104), (ENOBUFS, 105), (EISCONN, 106), (ENOTCONN, 107), (ESHUTDOWN, 108), (ETIMEDOUT, 110), (ECONNREFUSED, 111),
            (ELOOP, 40), (ENAMETOOLONG, 36), (EHOSTDOWN, 112), (EHOSTUNREACH, 113), (ENOTEMPTY, 39), (EDQUOT, 122), (ESTALE, 116),
            (ENOLCK, 37), (ENOSYS, 38), (EOVERFLOW, 75), (ECANCELED, 125), (EIDRM, 43), (ENOMSG, 42), (EILSEQ, 84), (EOPNOTSUPP, 95),
            (ETIME, 62), (ENODATA, 61),
        ]
        for (d, l) in pairs { #expect(lerr(d) == l, "darwin \(d)") }
    }

    @Test func darwinOnlyOnesAreEINVAL() {
        #expect(lerr(EBADARCH) == 22)
        #expect(lerr(EAUTH) == 22)
    }
}

@Suite struct FlagTests {
    @Test func openFlagsToDarwin() {
        #expect(oflags_l2d(0) == O_RDONLY)
        #expect(oflags_l2d(2) == O_RDWR)
        #expect(oflags_l2d(0o100 | 0o200 | 1) == O_CREAT | O_EXCL | O_WRONLY)
        #expect(oflags_l2d(0o400) == O_NOCTTY)
        #expect(oflags_l2d(0o1000) == O_TRUNC)
        #expect(oflags_l2d(0o2000) == O_APPEND)
        #expect(oflags_l2d(0o4000) == O_NONBLOCK)
        #expect(oflags_l2d(0o4010000) == O_SYNC)  // O_SYNC is __O_SYNC | O_DSYNC on Linux
        #expect(oflags_l2d(0o10000) == O_DSYNC)
        #expect(oflags_l2d(0o40000) == O_DIRECTORY)
        #expect(oflags_l2d(0o100000) == O_NOFOLLOW)
        #expect(oflags_l2d(0o2000000) == O_CLOEXEC)
    }

    @Test func openFlagsBack() {
        #expect(oflags_d2l(O_RDWR | O_APPEND | O_NONBLOCK) == 2 | 0o2000 | 0o4000)
        #expect(oflags_d2l(O_WRONLY | O_DSYNC) == 1 | 0o10000)
        #expect(oflags_d2l(O_CREAT) == 0)  // not a status flag: not reported
    }

    @Test func messageFlags() {
        #expect(msgf_l2d(1 | 2 | 4) == MSG_OOB | MSG_PEEK | MSG_DONTROUTE)
        #expect(msgf_l2d(0x20) == MSG_TRUNC)
        #expect(msgf_l2d(0x40) == MSG_DONTWAIT)
        #expect(msgf_l2d(0x80) == MSG_EOR)
        #expect(msgf_l2d(0x100) == MSG_WAITALL)
        #expect(msgf_l2d(0x4000) == 0)  // MSG_NOSIGNAL: the socket's own SO_NOSIGPIPE
        #expect(dkl_test_msgf_d2l(MSG_EOR | MSG_TRUNC | MSG_CTRUNC | MSG_PEEK) == 0x80 | 0x20 | 0x8 | 2)
    }

    @Test func devicesInLinuxEncoding() {
        #expect(dev_d2l(makedev(1, 3)) == 0x103)
        #expect(dev_d2l(makedev(136, 0)) == 0x8800)
        // a minor above 255 goes to bits 20..; a major above 4095 to bits 44..
        #expect(dev_d2l(makedev(8, 0x1234)) == (0x34 | (8 << 8) | (0x12 << 20)))
    }
}

@Suite struct SocketConversionTests {
    // an int option set, then read back (its result, and the value)
    func roundTrip(_ fd: Int32, _ lv: Int32, _ o: Int32, _ v: Int32) -> (Int64, Int64, Int32) {
        var x = v
        let s = so_opt(1, fd, lv, o, &x, 4, nil)
        var y: Int32 = -7
        var l: UInt32 = 4
        let g = so_opt(0, fd, lv, o, &y, 0, &l)
        return (s, g, y)
    }

    // Linux's numbers to Darwin's options, kept ones read back as set, Linux's bounds, and ENOPROTOOPT (92) for
    // one Linux has not; a level not the socket's: ENOPROTOOPT to set, EOPNOTSUPP (95) to read
    @Test func optionsAsLinuxHasThem() {
        let t = socket(AF_INET, SOCK_STREAM, 0)
        let u = socket(AF_INET, SOCK_DGRAM, 0)
        let x = socket(AF_UNIX, SOCK_STREAM, 0)
        defer {
            close(t)
            close(u)
            close(x)
        }
        #expect(roundTrip(t, 1, 2, 1) == (0, 0, 1))  // SO_REUSEADDR (Darwin's flag read back as 1)
        #expect(roundTrip(t, 1, 10, 1) == (0, 0, 1))  // SO_OOBINLINE
        #expect(roundTrip(t, 1, 12, 3) == (0, 0, 3))  // SO_PRIORITY, kept
        #expect(roundTrip(t, 1, 200, 1) == (-92, -92, -7))
        #expect(roundTrip(t, 6, 1, 1) == (0, 0, 1))  // TCP_NODELAY
        #expect(roundTrip(t, 6, 3, 1) == (0, 0, 1))  // TCP_CORK, kept
        #expect(roundTrip(t, 6, 4, 0).0 == -22)  // TCP_KEEPIDLE 0
        #expect(roundTrip(t, 6, 9, 5) == (0, 0, 7))  // TCP_DEFER_ACCEPT: as retransmissions, read back so
        #expect(roundTrip(t, 6, 99, 1) == (-92, -92, -7))
        #expect(roundTrip(u, 6, 1, 1) == (-92, -95, -7))  // TCP's on a UDP socket
        #expect(roundTrip(x, 0, 1, 1) == (-95, -95, -7))  // IP's on a unix socket
        #expect(roundTrip(t, 0, 2, 0).0 == -22)  // IP_TTL 0
        var lg: (Int32, Int32) = (1, 5)
        #expect(so_opt(1, t, 1, 13, &lg, 8, nil) == 0)  // SO_LINGER: seconds
        var back: (Int32, Int32) = (0, 0)
        var l: UInt32 = 8
        #expect(so_opt(0, t, 1, 13, &back, 0, &l) == 0)
        #expect(back == (1, 5) && l == 8)
        var dom: Int32 = 0
        l = 4
        #expect(so_opt(0, u, 1, 39, &dom, 0, &l) == 0 && dom == 2)  // SO_DOMAIN
    }

    @Test func inet6AddressesBothWays() {
        var la = [UInt8](repeating: 0, count: 28)
        la[0] = 10  // AF_INET6 is 10 on Linux
        la[2] = 0x1f
        la[3] = 0x90  // port 8080
        la[23] = 1  // ::1
        var ss = sockaddr_storage()
        var dl: socklen_t = 0
        #expect(sockaddr_l2d(la, 28, &ss, &dl) == 0)
        #expect(dl == 28)
        #expect(ss.ss_family == UInt8(AF_INET6))
        #expect(ss.ss_len == 28)
        var back = [UInt8](repeating: 0xee, count: 32)
        var n: UInt32 = 32
        sockaddr_d2l(&ss, dl, &back, &n)
        #expect(n == 28)
        #expect(Array(back[0..<28]) == la)
        // a short buffer gets what fits, and the full length
        var short = [UInt8](repeating: 0xee, count: 8)
        var sn: UInt32 = 4
        sockaddr_d2l(&ss, dl, &short, &sn)
        #expect(sn == 28)
        #expect(Array(short[0..<4]) == [10, 0, 0x1f, 0x90])
        #expect(short[4] == 0xee)
        sockaddr_d2l(&ss, dl, nil, &sn)  // nowhere to write: nothing happens
    }

    @Test func anOversizedAddressIsClamped() {
        let la = [UInt8](repeating: 0, count: 300)
        var ss = sockaddr_storage()
        var dl: socklen_t = 0
        #expect(sockaddr_l2d(la, 300, &ss, &dl) == 0)
        #expect(Int(dl) == MemoryLayout<sockaddr_storage>.size)
    }
}

@Suite struct TermiosTests {
    @Test func speedsBothWays() {
        #expect(dkl_test_lspeed(0) == 0)
        #expect(dkl_test_lspeed(9600) == 13)
        #expect(dkl_test_lspeed(38400) == 15)
        #expect(dkl_test_lspeed(57600) == 0x1001)
        #expect(dkl_test_lspeed(115_200) == 0x1002)
        #expect(dkl_test_lspeed(1_000_000) == 0x1008)
        #expect(dkl_test_lspeed(12345) == 15)  // no such Linux speed: B38400
        #expect(dkl_test_dspeed(13) == 9600)
        #expect(dkl_test_dspeed(0x1002) == 115_200)
        #expect(dkl_test_dspeed(0x1002 | 0o60) == 115_200)  // CSIZE bits around it
        #expect(dkl_test_dspeed(0x100f) == 38400)  // past the high table
    }

    private func sample() -> termios {
        var d = termios()
        d.c_iflag = tcflag_t(ICRNL | IXON | IUTF8)
        d.c_oflag = tcflag_t(OPOST | ONLCR)
        d.c_cflag = tcflag_t(CS8 | CREAD | HUPCL)
        d.c_lflag = tcflag_t(ISIG | ICANON | ECHO | ECHOE | IEXTEN | ALTWERASE)
        withUnsafeMutableBytes(of: &d.c_cc) { cc in
            for k in 0..<cc.count { cc[k] = vdisable }
            cc[Int(VINTR)] = 3
            cc[Int(VEOF)] = 4
            cc[Int(VMIN)] = 1
            cc[Int(VTIME)] = 0
        }
        cfsetspeed(&d, speed_t(B9600))
        return d
    }

    @Test func darwinToLinux() {
        var d = sample()
        var l = dkl_test_ltermios()
        dkl_test_termios_to_linux(&d, &l)
        #expect(l.iflag == 0o400 | 0o2000 | 0o40000)  // ICRNL IXON IUTF8
        #expect(l.oflag == 0o1 | 0o4)  // OPOST ONLCR
        #expect(l.cflag == 0o60 | 0o200 | 0o2000 | 13)  // CS8 CREAD HUPCL B9600
        #expect(l.lflag == 0o1 | 0o2 | 0o10 | 0o20 | 0o100000)  // ISIG ICANON ECHO ECHOE IEXTEN
        let cc = withUnsafeBytes(of: l.cc) { Array($0) }
        #expect(cc[0] == 3)  // VINTR
        #expect(cc[4] == 4)  // VEOF
        #expect(cc[6] == 1)  // VMIN
        #expect(cc[5] == 0)  // VTIME
        #expect(cc[1] == 0)  // VQUIT disabled: 0 on Linux
        #expect(l.ispeed == 9600 && l.ospeed == 9600)
    }

    @Test func linuxToDarwinKeepsDarwinOnlyFlags() {
        var d = sample()
        var l = dkl_test_ltermios()
        dkl_test_termios_to_linux(&d, &l)
        l.lflag &= ~UInt32(0o10)  // -echo
        l.iflag |= 0o4000  // IXANY
        l.cflag = (l.cflag & ~UInt32(0o60 | 0x100f)) | 0o40 | 0x1002  // CS7, B115200
        withUnsafeMutableBytes(of: &l.cc) { $0[2] = 0 }  // VERASE disabled
        var out = sample()
        dkl_test_termios_to_darwin(&l, &out)
        #expect(out.c_lflag & tcflag_t(ECHO) == 0)
        #expect(out.c_lflag & tcflag_t(ICANON) != 0)
        #expect(out.c_lflag & tcflag_t(ALTWERASE) != 0)  // not Linux's to change
        #expect(out.c_lflag & tcflag_t(NOKERNINFO) != 0)  // ^T stays Darwin's own
        #expect(out.c_iflag & tcflag_t(IXANY) != 0)
        #expect(out.c_cflag & tcflag_t(CSIZE) == tcflag_t(CS7))
        #expect(cfgetospeed(&out) == 115_200)
        let cc = withUnsafeBytes(of: out.c_cc) { Array($0) }
        #expect(cc[Int(VERASE)] == vdisable)
        #expect(cc[Int(VINTR)] == 3)
        #expect(cc[Int(VMIN)] == 1)
    }
}
