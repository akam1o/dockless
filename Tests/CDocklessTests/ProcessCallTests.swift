// What sys/ answers about the process and the machine: identities, uname, limits, clocks, prctl and
// capabilities, and the /proc and /etc files it writes (sys/procfs.c).
import CDockless
import Foundation
import Testing

extension Engine {
    @Suite struct ProcessCallTests {
        @Test func identitiesAreTrackedNeverRefused() {
            let b = Box()
            let r = b.buf(4)
            let e = b.buf(4)
            let s = b.buf(4)
            func resuid() -> [UInt32] {
                #expect(sys(148, addr(r), addr(e), addr(s)) == 0)
                return [r, e, s].map { $0.load(as: UInt32.self) }
            }
            func resgid() -> [UInt32] {
                #expect(sys(150, addr(r), addr(e), addr(s)) == 0)
                return [r, e, s].map { $0.load(as: UInt32.self) }
            }
            #expect(resuid() == [0, 0, 0])
            #expect(sys(147, 1, 2, 3) == 0)  // setresuid
            #expect(resuid() == [1, 2, 3])
            #expect(sys(147, reg(-1), reg(-1), 9) == 0)  // -1 keeps
            #expect(resuid() == [1, 2, 9])
            #expect(sys(146, 5) == 0)  // setuid, not root: the effective one only
            #expect(resuid() == [1, 5, 9])
            #expect(sys(145, 0, 0) == 0)  // setreuid: back to root
            #expect(resuid() == [0, 0, 0])
            #expect(sys(146, 7) == 0)  // setuid as root: all three
            #expect(resuid() == [7, 7, 7])
            #expect(sys(174) == 7 && sys(175) == 7)
            #expect(sys(151, 8) == 7)  // setfsuid: the old one
            #expect(sys(175) == 8)
            #expect(sys(149, 1, 2, 3) == 0)
            #expect(resgid() == [1, 2, 3])
            #expect(sys(144, 4) == 0)  // setgid, not root (euid 8)
            #expect(resgid() == [1, 4, 3])
            #expect(sys(143, reg(-1), 6) == 0)  // setregid
            #expect(resgid() == [1, 6, 6])
            #expect(sys(176) == 1 && sys(177) == 6)
            #expect(sys(152, 3) == 6)
            let groups = b.buf(8)
            #expect(sys(158, 2, addr(groups)) == 1)
            #expect(groups.load(as: UInt32.self) == 3)
            #expect(sys(158, 0, 0) == 1)
            #expect(sys(159, 0, 0) == 0)  // setgroups
            // capabilities: none for a non-root guest
            let hdr = b.buf(8)
            let data = b.buf(24)
            hdr.storeBytes(of: UInt32(0x2008_0522), as: UInt32.self)
            #expect(sys(90, addr(hdr), addr(data)) == 0)
            #expect(data.load(as: UInt32.self) == 0)
            sys(147, 0, 0, 0)
            sys(149, 0, 0, 0)
            #expect(sys(90, addr(hdr), addr(data)) == 0)
            #expect(data.load(as: UInt32.self) == 0xffff_ffff)
            #expect(data.load(fromByteOffset: 12, as: UInt32.self) == 0x1ff)
            hdr.storeBytes(of: UInt32(0x1998_0330), as: UInt32.self)  // version 1: one set
            #expect(sys(90, addr(hdr), addr(data)) == 0)
            #expect(sys(91, addr(hdr), addr(data)) == 0)  // capset: accepted
            hdr.storeBytes(of: UInt32(1), as: UInt32.self)
            #expect(sys(90, addr(hdr), 0) == 0)  // a probe: the version it should have used
            #expect(hdr.load(as: UInt32.self) == 0x2008_0522)
            hdr.storeBytes(of: UInt32(1), as: UInt32.self)
            #expect(sys(90, addr(hdr), addr(data)) == -22)
            sys_set_ids("10:11:12:13:14:15")
            #expect(resuid() == [10, 11, 12] && resgid() == [13, 14, 15])
        }

        @Test func unameIsLinuxOnTheContainersHost() {
            let b = Box()
            let u = b.buf(6 * 65)
            sys_set_hostname("web-1")
            #expect(sys(160, addr(u)) == 0)
            #expect(cstring(u) == "Linux")
            #expect(cstring(u + 65) == "web-1")
            #expect(cstring(u + 130) == "6.8.0-dockless")
            #expect(cstring(u + 260) == "aarch64")
            var out = [CChar](repeating: 0, count: 64)
            sys_hostname(&out, 64)
            #expect(str(out) == "web-1")
            sys_set_hostname("")
            sys_hostname(&out, 64)
            #expect(!str(out).isEmpty)  // the Mac's
        }

        @Test func limitsAndUsage() {
            let b = Box()
            let l = b.buf(16)
            #expect(sys(261, 0, 7, 0, addr(l)) == 0)  // prlimit64 RLIMIT_NOFILE
            #expect(l.load(as: UInt64.self) == 1024 && l.load(fromByteOffset: 8, as: UInt64.self) == 4096)
            #expect(sys(163, 3, addr(l)) == 0)  // getrlimit RLIMIT_STACK
            #expect(l.load(as: UInt64.self) == 8 << 20)
            #expect(sys(163, 9, addr(l)) == 0)
            #expect(l.load(as: UInt64.self) == ~0)  // the rest: unlimited
            #expect(sys(261, 0, 7, addr(l), 0) == 0)  // setting: accepted
            let ru = b.buf(144)
            #expect(sys(165, 0, addr(ru)) == 0)
            #expect(sys(165, reg(-1), addr(ru)) == 0)
            let t = b.buf(32)
            #expect(sys(153, addr(t)) > 0)  // times
            #expect(sys(153, 0) > 0)
            let si = b.buf(112)
            #expect(sys(179, addr(si)) == 0)  // sysinfo
            #expect(si.load(fromByteOffset: 32, as: UInt64.self) == 16 << 30)
            #expect(si.load(fromByteOffset: 104, as: UInt32.self) == 1)
            let mask = b.buf(8)
            #expect(sys(123, 0, 8, addr(mask)) == 8)  // sched_getaffinity
            #expect(mask.load(as: UInt64.self).nonzeroBitCount == min(64, ProcessInfo.processInfo.processorCount))
            #expect(sys(123, 0, 4, addr(mask)) == -22)
            #expect(sys(122, 0, 8, addr(mask)) == 0)
            #expect(sys(124) == 0)
            let old = sys(166, 0o27)  // umask
            #expect(sys(166, UInt64(old)) == 0o27)
            #expect(sys(155, 0) == Int64(getpgrp()))
        }

        @Test func clocks() {
            let b = Box()
            let ts = b.buf(16)
            for id: UInt64 in [0, 1, 2, 3, 4, 7] { #expect(sys(113, id, addr(ts)) == 0) }
            #expect(sys(114, 1, addr(ts)) == 0)
            #expect(ts.load(fromByteOffset: 8, as: Int64.self) == 1000)
            #expect(sys(114, 1, 0) == 0)
            let tv = b.buf(16)
            let tz = b.buf(8)
            tz.storeBytes(of: UInt64.max, as: UInt64.self)
            #expect(sys(169, addr(tv), addr(tz)) == 0)
            #expect(tv.load(as: Int64.self) > 1_700_000_000)
            #expect(tz.load(as: UInt64.self) == 0)
            ts.storeBytes(of: Int64(0), as: Int64.self)
            ts.storeBytes(of: Int64(1000), toByteOffset: 8, as: Int64.self)
            #expect(sys(101, addr(ts), 0) == 0)  // nanosleep
            #expect(sys(115, 1, 0, addr(ts), 0) == 0)  // clock_nanosleep, relative
            ts.storeBytes(of: Int64(1), as: Int64.self)  // TIMER_ABSTIME, long past
            #expect(sys(115, 1, 1, addr(ts), 0) == 0)
            var now = timespec()
            clock_gettime(CLOCK_REALTIME, &now)
            ts.storeBytes(of: Int64(now.tv_sec), as: Int64.self)
            ts.storeBytes(of: Int64(now.tv_nsec) + 1_000_000, toByteOffset: 8, as: Int64.self)
            #expect(sys(115, 0, 1, addr(ts), 0) == 0)  // a millisecond ahead
        }

        @Test func prctlAnswersWhatEntrypointsAsk() {
            let b = Box()
            let name = b.buf(16)
            #expect(sys(167, 16, addr(name)) == 0)  // PR_GET_NAME
            #expect(cstring(name) == "dockless")
            #expect(sys(167, 3) == 1)  // PR_GET_DUMPABLE
            #expect(sys(167, 23, 10) == 1)  // PR_CAPBSET_READ
            #expect(sys(167, 23, 41) == -22)
            #expect(sys(167, 39) == 0)  // PR_GET_NO_NEW_PRIVS
            #expect(sys(167, 38, 2) == -22)  // PR_SET_NO_NEW_PRIVS takes 1 only
            #expect(sys(167, 38, 1) == 0 && sys(167, 39) == 1)  // and keeps it (exec then ignores set-ID bits)
            #expect(sys(167, 27) == 0)
            #expect(sys(167, 47, 1) == 0)
            #expect(sys(167, 15, b.c("x")) == 0)  // PR_SET_NAME: accepted
            #expect(sys(167, 0x5961_6d61, 0) == 0)  // PR_SET_PTRACER: accepted
            #expect(sys(167, 0) == -22 && sys(167, 0xcafe_babe) == -22)  // an option Linux has not: EINVAL
            for o in [17, 18, 48, 49, 71, 78] { #expect(sys(167, UInt64(o)) == -22, "\(o)") }  // none (6.8's), or later
            for o in [5, 9, 11, 19, 25, 43, 45, 50, 63, 69] { #expect(sys(167, UInt64(o)) == -22, "\(o)") }  // not arm64's, or no SVE, SME
            for o in [1, 2, 4, 36, 37, 55, 65] { #expect(sys(167, UInt64(o)) == 0, "\(o)") }  // taken
            #expect(sys(167, 0x5356_4d41, 0) == 0)  // PR_SET_VMA
        }

        @Test func memoryProbesAndRandomness() {
            let b = Box()
            let page = mmap(nil, 3 * 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0)!
            munmap(page + 16384, 16384)  // a hole in the middle
            defer {
                munmap(page, 16384)
                munmap(page + 2 * 16384, 16384)
            }
            let vec = b.buf(4)
            #expect(sys(232, addr(page), 16384, addr(vec)) == 0)  // mincore
            #expect(vec.load(as: UInt8.self) == 1)
            #expect(sys(232, addr(page + 16384), 4096, addr(vec)) == -12)  // nothing mapped: ENOMEM
            let r = b.buf(32)
            #expect(sys(278, addr(r), 32, 0) == 32)  // getrandom
            #expect(UnsafeRawBufferPointer(start: r, count: 32).contains { $0 != 0 })
            #expect(sys(99, 0) == -38)  // set_robust_list
            #expect(sys(293, 0) == -38)  // rseq
            #expect(sys(450) == -38)  // unknown
            #expect(sys(-1) == -38)
        }

        @Test func procFilesForThisProcess() throws {
            let b = Box()
            b.dir("/usr/bin")
            b.file("/usr/bin/app", mode: 0o755)
            dkl_test_set_exe("/usr/bin/app")
            sys_set_hostname("h1")
            func file(_ guest: String) -> String? {
                var out = [CChar](repeating: 0, count: 4096)
                return proc_path(guest, &out, 1) == 0 ? b.text(str(out)) : nil
            }
            #expect(file("/proc/self/stat")?.hasPrefix("\(getpid()) (app) R ") == true)
            #expect(file("/proc/\(getpid())/stat")?.hasPrefix("\(getpid()) (app)") == true)
            #expect(file("/proc/thread-self/status")?.contains("Name:\tapp\n") == true)
            #expect(file("/proc/self/cmdline") == "/usr/bin/app\0")
            #expect(file("/proc/meminfo")?.hasPrefix("MemTotal: ") == true)
            #expect(file("/proc/cpuinfo")?.components(separatedBy: "processor\t:").count == ProcessInfo.processInfo.processorCount + 1)
            #expect(file("/proc/stat")?.contains("cpu0 ") == true)
            #expect(file("/proc/uptime")?.hasSuffix(" 0.00\n") == true)
            #expect(file("/proc/loadavg") == "0.00 0.00 0.00 1/1 1\n")
            #expect(file("/proc/version")?.hasPrefix("Linux version 6.8.0-dockless") == true)
            #expect(file("/proc/self/cgroup") == "0::/\n")
            #expect(file("/proc/self/mountinfo")?.contains("overlay") == true)
            #expect(file("/proc/self/mounts") == "overlay / overlay rw 0 0\n")
            #expect(file("/proc/mounts") == "overlay / overlay rw 0 0\n")
            #expect(file("/proc/sys/kernel/hostname") == "h1\n")
            #expect(file("/proc/sys/kernel/ostype") == "Linux\n")
            #expect(file("/proc/sys/kernel/osrelease") == "6.8.0-dockless\n")
            #expect(file("/proc/sys/vm/overcommit_memory") == "1\n")
            #expect(file("/proc/sys/net/core/somaxconn") == "4096\n")
            #expect(file("/proc/nothing") == nil)
            var out = [CChar](repeating: 0, count: 4096)
            #expect(proc_path("/proc/self", &out, 1) == 0)
            #expect(str(out).hasPrefix(b.priv + "/proc-"))
            #expect(proc_path("/proc/self/fd/3", &out, 1) == 0 && str(out) == "/dev/fd/3")
            #expect(proc_path("/proc/self/fd", &out, 1) == 0 && str(out) == "/dev/fd")
            #expect(proc_path("/proc/self/exe", &out, 1) == 0 && str(out) == b.host("/usr/bin/app"))
            #expect(proc_path("/proc/self/root", &out, 1) == 0 && str(out) == b.root)
            #expect(proc_path("/proc/self/cwd", &out, 1) == 0)
            #expect(b.resolve("/proc/meminfo").0 == 0)  // the same through path resolution
            // readlink of /proc/self/exe and of an fd, without a VM's own /proc
            let target = b.buf(256)
            #expect(sys(78, atFdcwd, b.c("/proc/self/exe"), addr(target), 256) == 12)
            #expect(cstring(target, 12) == "/usr/bin/app")
            let fd = b.open("/usr/bin/app")
            #expect(sys(78, atFdcwd, b.c("/proc/self/fd/\(fd)"), addr(target), 256) == 12)
            #expect(cstring(target, 12) == "/usr/bin/app")
            #expect(sys(78, atFdcwd, b.c("/proc/self/fd/9999"), addr(target), 256) == -2)
            sys_close(fd)
        }

        @Test func resolvConfKeepsIPv4NameServers() {
            let b = Box()
            #expect(String(cString: sys_private_dir()) == b.priv)
            sys_prepare_resolv()
            let text = b.text(b.priv + "/resolv.conf") ?? ""
            let lines = text.split(separator: "\n")
            #expect(!lines.isEmpty)
            for l in lines {
                #expect(l.hasPrefix("nameserver "))
                var a = in_addr()
                #expect(inet_pton(AF_INET, String(l.dropFirst(11)), &a) == 1)
            }
        }
    }
}
