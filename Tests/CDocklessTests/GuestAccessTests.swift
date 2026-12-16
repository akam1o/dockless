// Guest addresses through actual system calls, including while the task is blocked in Darwin.
import CDockless
import Foundation
import Testing

// Two iovecs in a pipe read. The other thread can fork or replace the destination once the
// read is holding its frames. Close the writer even if the read failed before taking the pins.
func whileReading(_ g: GuestProcess, at a: UInt64, _ body: () -> Void) throws {
    let (r, w) = pipePair()
    let fd = fd_install(g.p, r, 0, 0)
    let v = g.u64(a, 4, a + 4, 4)
    let result = Held<Int64>()
    let done = DispatchSemaphore(value: 0)
    Thread {
        result.value = g.call(65, UInt64(fd), v, 2)
        done.signal()
    }.start()
    for _ in 0..<1000 {
        if dkl_test_pinned(g.m, a) != 0 { break }
        usleep(1000)
    }
    let pinned = dkl_test_pinned(g.m, a) != 0
    if pinned { body() }
    var data: UInt64 = 0xaaaa_bbbb_cccc_dddd
    #expect(write(w, &data, 8) == 8)
    close(w)
    done.wait()
    try #require(pinned)
    try #require(result.value == 8)
    #expect(dkl_test_pinned(g.m, a) == 0)
    #expect(dkl_test_pinned(g.m, a + 4) == 0)
}

extension Engine {
    @Suite struct GuestAccessTests {
        @Test func directoryWritesWholeEntries() throws {
            let b = Box()
            let g = GuestProcess(b)
            let hole: UInt64 = 0x1010_0000
            b.dir("/empty")
            try #require(g.call(56, atFdcwd, g.string("/empty"), 0o40000) == 0)
            #expect(g.call(61, 0, hole, 8) == -22)  // too small even for "."
            #expect(g.call(61, 0, hole, 4096) == -14)
            #expect(g.call(61, 0, hole - 24, 4096) == 24)
            #expect(g.read(hole - 5, 2) == ".\0")
            #expect(g.call(61, 0, hole - 24, 4096) == 24)
            #expect(g.read(hole - 5, 3) == "..\0")
            #expect(g.call(61, 0, hole, 4096) == 0)
            #expect(g.call(61, 0, (1 << 48) - 1, 4096) == -14)
        }

        @Test func shortReadsAndEndOfFile() throws {
            let b = Box()
            let g = GuestProcess(b)
            let hole: UInt64 = 0x1010_0000
            b.file("/ab", "xy")
            b.link("/link", to: "ab")
            try #require(g.call(56, atFdcwd, g.string("/ab"), 0) == 0)
            let v = g.u64(hole, 1)
            #expect(g.call(65, 0, v, 1) == -14)  // still at the start
            #expect(g.call(63, 0, hole - 2, 4096) == 2)
            #expect(g.read(hole - 2, 2) == "xy")
            #expect(g.call(63, 0, hole, 4096) == 0)
            #expect(g.call(65, 0, v, 1) == 0)
            #expect(g.call(67, 0, 0, 4096, 2) == 0)
            #expect(g.call(69, 0, v, 1, 2) == 0)
            #expect(g.call(286, 0, v, 1, reg(-1)) == 0)
            #expect(g.call(63, 0, (1 << 48) - 1, 2) == -14)
            #expect(g.call(69, 0, g.u64(hole - 1, 1, 1 << 48, 1), 2, 0) == -14)
            #expect(g.call(78, atFdcwd, g.string("/link"), hole - 2, 4096) == 2)
            #expect(g.read(hole - 2, 2) == "ab")
            #expect(g.call(17, hole - 2, 4096) == 2)
            #expect(g.read(hole - 2, 2) == "/\0")
        }

        @Test(arguments: [1, 2, 5] as [UInt64]) func unnamedPeer(type: UInt64) throws {
            let b = Box()
            let g = GuestProcess(b)
            let hole: UInt64 = 0x1010_0000
            try #require(g.call(199, 1, type | 0o4000, 0, g.alloc(8)) == 0)
            let data = g.alloc(8)
            let msg = g.u64(hole, 128, g.u64(data, 8), 1, 0, 0, 0)
            try #require(g.call(64, 0, g.string("x"), 1) == 1)
            #expect(g.call(212, 1, msg, 0) == 1)
            #expect(g.read(data, 1) == "x")
            #expect(g.load(msg + 8, as: UInt32.self) == 0)
            let len = g.u64(128)
            try #require(g.call(64, 0, g.string("y"), 1) == 1)
            #expect(g.call(207, 1, data, 8, 0, hole, len) == 1)
            #expect(g.read(data, 1) == "y")
            #expect(g.load(len, as: UInt32.self) == 0)
        }

        @Test(arguments: [1023, 1024]) func rightsAfterPayload(count: Int) throws {
            let b = Box()
            let g = GuestProcess(b)
            try #require(g.call(199, 1, 2 | 0o4000, 0, g.alloc(8)) == 0)
            try #require(g.call(59, g.alloc(8), 0o4000) == 0)
            let control = g.u64(20, 0x1_0000_0001, 3)
            let msg = g.u64(0, 0, g.u64(g.string("ab"), 2), 1, control, 24, 0)
            try #require(g.call(211, 0, msg, 0) == 2)
            let data = g.alloc(2 * count)
            let iov = g.alloc(16 * count)
            var v: [UInt64] = [control + 16, 1]
            for i in 1..<count { v += [data + UInt64(2 * i), 1] }
            try #require(user_write(g.m, iov, v, v.count * 8) == 0)
            g.store(msg + 16, iov)
            g.store(msg + 24, UInt64(count))
            try #require(g.call(212, 1, msg, 0) == 2)
            #expect(g.read(data + 2, 1) == "b")
            #expect(g.load(control + 16, as: UInt32.self) == 4)
            #expect(dkl_test_pinned(g.m, control) == 0)
        }

        @Test func sparseFaultsAndReuse() throws {
            dkl_test_vm_memory()
            let before = dkl_test_chunks_in_use()
            let m = mm_new()!
            let gib: UInt64 = 1 << 30
            let a = 256 * gib
            let count: UInt64 = 600
            try #require(vm_mmap(m, a, count * gib, 3, 0x4032, -1, 0) == Int64(a))
            for i in 0..<count { guestStore(m, a + i * gib, i) }
            let child = mm_fork(m)!
            for i in (0..<count).reversed() {
                let va = a + i * gib
                guestStore(m, va, i + 1)
                #expect(guestLoad(child, va, as: UInt64.self) == i)
                #expect(guestLoad(m, va, as: UInt64.self) == i + 1)
            }
            mm_put(child)
            mm_put(m)
            #expect(dkl_test_chunks_in_use() == before)
            let next = mm_new()!
            for i in 0..<count {
                let va = a + i * gib
                #expect(vm_mmap(next, va, 4096, 3, 0x10_0022, -1, 0) == Int64(va))
                #expect(guestLoad(next, va, as: UInt64.self) == 0)
                guestStore(next, va, i + 1)
                vma_cut(next, va, va + 4096)
                unmap_range(next, va, va + 4096)
                #expect(user_ok(next, va, 1) == -14)
            }
            #expect(dkl_test_vma_count(next) == 0)
            mm_put(next)
            #expect(dkl_test_chunks_in_use() == before)
        }

        @Test(arguments: [4096, 16384] as [UInt64]) func forkAndRemapDuringRead(boundary: UInt64) throws {
            let b = Box()
            let g = GuestProcess(b)
            let a: UInt64 = 0x1001_0000 + boundary - 4
            let original: UInt64 = 0x1111_2222_3333_4444
            g.store(a + 4, UInt32(0))
            g.store(a, original)
            var child: OpaquePointer?
            defer { if let child { mm_put(child) } }
            try whileReading(g, at: a) {
                child = mm_fork(g.m)
                let page = a & ~4095
                #expect(vm_mmap(g.m, page, 4096, 3, 0x32, -1, 0) == Int64(page))
                g.store(a, UInt32(42))
            }
            #expect(guestLoad(try #require(child), a, as: UInt64.self) == original)
            #expect(g.load(a, as: UInt32.self) == 42)
            #expect(g.load(a + 4, as: UInt32.self) == 0xaaaa_bbbb)
            let page = a & ~4095
            #expect(vm_mprotect(g.m, page, 4096, 0) == 0)
            let second = mm_fork(g.m)!
            defer { mm_put(second) }
            #expect(vm_mprotect(second, page, 4096, 3) == 0)
            #expect(vm_mprotect(g.m, page, 4096, 3) == 0)
            #expect(vm_madvise(g.m, page, 8192, 4) == 0)
            #expect(g.load(a, as: UInt64.self) == 0)
            #expect(guestLoad(second, a, as: UInt64.self) == 0xaaaa_bbbb_0000_002a)
        }

        @Test func sharedReadStaysShared() throws {
            let b = Box()
            let g = GuestProcess(b)
            let a: UInt64 = 0x2000_0000
            try #require(vm_mmap(g.m, a, 16384, 3, 0x31, -1, 0) == Int64(a))
            var child: OpaquePointer?
            defer { if let child { mm_put(child) } }
            try whileReading(g, at: a) { child = mm_fork(g.m) }
            #expect(guestLoad(try #require(child), a, as: UInt64.self) == 0xaaaa_bbbb_cccc_dddd)
        }

        @Test(arguments: [2, 5] as [UInt64]) func recordHolesAndSplitBuffers(type: UInt64) throws {
            let b = Box()
            let g = GuestProcess(b)
            let edge: UInt64 = 0x1004_0000
            let hole: UInt64 = 0x1010_0000
            let fds = edge - 4
            g.store(edge, UInt32(99))
            #expect(g.call(199, 1, type, 0, hole - 4) == -14)
            try #require(g.call(199, 1, type | 0o4000, 0, fds) == 0)
            #expect(g.load(fds, as: UInt64.self) == 1 << 32)
            let dest = edge - 3
            let len = edge + 16382
            g.store(len, UInt32(4))
            #expect(g.call(209, 0, 1, 3, dest, len) == 0)
            #expect(g.load(dest, as: UInt32.self) == type)
            #expect(g.call(206, 0, hole - 4, 8) == -14)
            #expect(g.call(66, 0, g.u64(dest, 4, hole, 4), 2) == -14)
            #expect(dkl_test_pinned(g.m, dest) == 0)
            #expect(g.call(207, 1, dest, 8) == -11)
            let data: UInt64 = 0x1122_3344_5566_7788
            g.store(dest, data)
            try #require(g.call(206, 0, dest, 8) == 8)
            g.store(dest, UInt64(0))
            #expect(g.call(63, 1, 0, 0) == 0)
            #expect(g.call(207, 1, dest, 8, 0x2000) == -11)  // no queued errors
            #expect(g.call(207, 1, dest, 8, 0, dest + 8, hole) == -14)
            #expect(g.call(207, 1, hole - 4, 8) == -14)
            #expect(g.call(65, 1, g.u64(dest, 4, 1 << 48, 4), 2) == -14)
            #expect(g.call(207, 1, dest, 8) == 8)
            #expect(g.load(dest, as: UInt64.self) == data)
            #expect(g.call(207, 1, dest, 8) == -11)
        }

        @Test(arguments: [2, 5] as [UInt64]) func fragmentedVectorIsOneRecord(type: UInt64) throws {
            let b = Box()
            let g = GuestProcess(b)
            try #require(g.call(199, 1, type | 0o4000, 0, g.alloc(8)) == 0)
            let data: UInt64 = 0x1004_0000
            let v: UInt64 = 0x1008_0000 - 8
            var bytes = [UInt8](repeating: 0xee, count: 2048)
            var iov = [UInt64]()
            for i in 0..<1024 {
                iov.append(data + UInt64(2 * i))
                iov.append(1)
                bytes[2 * i] = UInt8(truncatingIfNeeded: i)
            }
            try #require(user_write(g.m, data, bytes, bytes.count) == 0)
            try #require(user_write(g.m, v, iov, iov.count * 8) == 0)
            #expect(g.call(66, 0, v, 1025) == -22)
            try #require(g.call(66, 0, v, 1024) == 1024)
            var result = [UInt8](repeating: 0xee, count: 2048)
            try #require(user_write(g.m, data, result, result.count) == 0)
            try #require(g.call(65, 1, v, 1024) == 1024)
            #expect(user_read(g.m, data, &result, 2048) == 0)
            #expect(result == bytes)
            try #require(g.call(64, 0, g.string("abc"), 3) == 3)
            try #require(g.call(65, 1, v, 1024) == 3)
            #expect(g.load(data, as: UInt64.self) == 0xee03_ee63_ee62_ee61)
            #expect(g.call(65, 1, v, 1024) == -11)
            #expect(dkl_test_pinned(g.m, data) == 0)
        }

        @Test(arguments: [2, 5] as [UInt64]) func splitMessageAndRights(type: UInt64) throws {
            let b = Box()
            let g = GuestProcess(b)
            try #require(g.call(199, 1, type | 0o4000, 0, g.alloc(8)) == 0)
            try #require(g.call(59, g.alloc(8), 0o4000) == 0)
            let msg: UInt64 = 0x1002_0000 - 30
            let control: UInt64 = 0x1004_0000 - 18
            let iov: UInt64 = 0x1006_0000 - 5
            let payload: UInt64 = 0x1008_0000 - 2
            for va in [msg + 32, control + 20, iov + 8, payload + 2] { g.store(va, UInt8(0)) }
            let header: [UInt64] = [0, 0, iov, 1, control, 24, 0, 0]
            let rights: [UInt64] = [20, 0x1_0000_0001, 3]
            try #require(user_write(g.m, msg, header, 64) == 0)
            try #require(user_write(g.m, iov, [payload, 4], 16) == 0)
            try #require(user_write(g.m, control, rights, 24) == 0)
            g.store(payload, UInt32(0xfeed_cafe))
            #expect(g.call(269, 0, msg, 1) == 1)
            #expect(g.load(msg + 56, as: UInt32.self) == 4)
            #expect(g.load(control + 16, as: UInt32.self) == 3)
            g.store(payload, UInt32(0))
            g.store(control + 16, UInt64(0))
            g.store(msg + 32, UInt64(0x1010_0000 - 16))
            #expect(g.call(212, 1, msg, 0) == -14)
            #expect(dkl_test_pinned(g.m, payload) == 0)
            g.store(msg + 32, control)
            try #require(g.call(212, 1, msg, 0) == 4)
            #expect(g.load(payload, as: UInt32.self) == 0xfeed_cafe)
            #expect(g.load(msg + 40, as: UInt64.self) == 24)
            #expect(g.load(control, as: UInt64.self) == 20)
            try #require(g.load(control + 16, as: UInt32.self) == 4)
            #expect(g.call(64, 4, payload, 4) == 4)
            #expect(g.call(63, 2, iov, 4) == 4)
            #expect(g.load(iov, as: UInt32.self) == 0xfeed_cafe)
        }

        @Test func residencyProtectionAndFixedPlacement() throws {
            let b = Box()
            let g = GuestProcess(b)
            let a: UInt64 = (512 << 30) - 16384
            let output: UInt64 = 0x1002_0000 - 2
            try #require(g.call(222, a, 32768, 3, 0x10_0022, reg(-1)) == Int64(a))
            #expect(g.call(222, a + 4096, 4096, 3, 0x10_0022, reg(-1)) == -17)
            #expect(g.call(222, a, UInt64.max, 3, 0x32, reg(-1)) == -12)
            #expect(g.call(232, a, 32768, output) == 0)
            #expect(g.load(output, as: UInt64.self) == 0)
            g.store(a, UInt64(0x1234))
            #expect(g.call(226, a, 16384, 0) == 0)
            #expect(g.call(232, a, 32768, output) == 0)
            #expect(g.load(output, as: UInt64.self) == 0x0101_0101)
            #expect(g.call(232, a + 1, 4096, output) == -22)
            #expect(g.call(232, a + 32768, 4096, output) == -12)
            #expect(g.call(232, a, 4096, a) == -14)
            let dst: UInt64 = 1 << 42
            try #require(g.call(216, a, 16384, 16384, 3, dst) == Int64(dst))
            #expect(user_ok(g.m, dst, 8) == -14)
            #expect(g.call(226, dst, 16384, 3) == 0)
            #expect(g.load(dst, as: UInt64.self) == 0x1234)
        }

        @Test func splitPathsAndShortFileIO() throws {
            let b = Box()
            let g = GuestProcess(b)
            let path: UInt64 = (1 << 40) - 3
            let output: UInt64 = 0x1004_0000 - 47
            let last: UInt64 = 0x1010_0000 - 3
            b.file("/hello", "abcdefgh")
            try #require(g.call(222, path - 16381, 32768, 3, 0x32, reg(-1)) > 0)
            g.store(path + 3, UInt32(0))
            #expect(user_write(g.m, path, "/hello", 7) == 0)
            #expect(g.call(291, atFdcwd, path, 0, 0x7ff, output) == 0)
            #expect(g.load(output + 40, as: UInt64.self) == 8)
            try #require(g.call(56, atFdcwd, path, 2) == 0)
            #expect(g.call(67, 0, last, 8, 0) == 3)
            #expect(g.read(last, 3) == "abc")
            #expect(g.call(68, 0, last, 8, 4) == 3)
            #expect(g.call(67, 0, output, 8, 0) == 8)
            #expect(g.read(output, 8) == "abcdabch")
            #expect(g.call(67, 0, last + 3, 1, 0) == -14)
            #expect(g.call(56, atFdcwd, last, 0) == -14)
            #expect(g.call(226, path + 3, 4096, 1) == 0)
            #expect(g.call(79, atFdcwd, path, path, 0) == -14)
            #expect(g.call(226, path + 3, 4096, 0) == 0)
            #expect(user_write(g.m, path, "/he", 3) == 0)
            #expect(g.call(56, atFdcwd, path, 0) == -14)
            #expect(g.call(56, atFdcwd, path | (1 << 48), 0) == -14)
            #expect(g.call(57, 0) == 0)
        }

        @Test func splitSignalsAndReadiness() throws {
            let b = Box()
            let g = GuestProcess(b)
            let a: UInt64 = 0x1004_0000 - 3
            let bad: UInt64 = 0x1010_0000 - 3
            g.store(a + 3, UInt8(0))
            g.store(a, UInt64(1 << 9))
            #expect(g.call(135, 2, a, a, 8) == 0)
            #expect(g.load(a, as: UInt64.self) == 0)
            #expect(g.call(135, 2, 0, a, 8) == 0)
            #expect(g.load(a, as: UInt64.self) == 1 << 9)
            #expect(g.call(135, 2, bad, 0, 8) == -14)
            #expect(g.call(134, 10, bad, 0, 8) == -14)
            #expect(g.call(134, 10, 0, bad, 8) == -14)
            try #require(g.call(59, a, 0o4000) == 0)
            try #require(g.call(20, 0) == 2)
            g.store(a, UInt64(1))
            g.store(a + 8, UInt64(0xfeed))
            #expect(g.call(21, 2, 1, 0, bad) == -14)
            try #require(g.call(21, 2, 1, 0, a) == 0)
            #expect(g.call(64, 1, a, 1) == 1)
            g.store(a + 8, UInt64(0))
            #expect(g.call(22, 2, a, 1, 0, 0, 8) == 1)
            #expect(g.load(a + 8, as: UInt64.self) == 0xfeed)
            #expect(g.call(21, 2, 2, 0, 0) == 0)
            g.store(a, UInt64(1))
            #expect(g.call(72, 1, a, 0, 0, g.u64(0, 0), 0) == 1)
            #expect(g.load(a, as: UInt64.self) == 1)
            #expect(g.call(72, 1, bad, 0, 0, g.u64(0, 0), 0) == -14)
        }

        @Test func protectionInsideAChunkStopsFileIO() throws {
            let b = Box()
            let g = GuestProcess(b)
            b.file("/data", "abcdEFGH")
            try #require(g.call(56, atFdcwd, g.string("/data"), 0) == 0)
            let dest: UInt64 = 0x1004_0000 + 4092
            g.store(dest, UInt64.max)
            #expect(g.call(226, dest + 4, 4096, 1) == 0)
            let child = mm_fork(g.m)!
            defer { mm_put(child) }
            #expect(g.call(67, 0, dest, 8, 0) == 4)
            #expect(g.read(dest, 4) == "abcd")
            #expect(g.load(dest + 4, as: UInt32.self) == UInt32.max)
            #expect(guestLoad(child, dest, as: UInt64.self) == UInt64.max)
            #expect(g.call(67, 0, dest + 4, 4, 4) == -14)
            #expect(g.call(226, dest + 4, 4096, 3) == 0)
            #expect(g.call(67, 0, dest, 8, 0) == 8)
            #expect(g.read(dest, 8) == "abcdEFGH")
            #expect(guestLoad(child, dest, as: UInt64.self) == UInt64.max)
        }

        @Test func skewSharedBuffers() throws {
            let b = Box()
            let g = GuestProcess(b)
            b.file("/view", String(repeating: ".", count: 32768))
            try #require(g.call(56, atFdcwd, g.string("/view"), 2) == 0)
            let aligned: UInt64 = 1 << 37
            let skew: UInt64 = 1 << 38
            try #require(g.call(222, aligned, 32768, 3, 0x11, 0, 0) == Int64(aligned))
            try #require(g.call(222, skew, 24576, 3, 0x11, 0, 4096) == Int64(skew))
            // The second view crosses a backing chunk after its third page.
            let a = aligned + 16380
            let s = skew + 12284
            g.store(a + 4, UInt32(0))
            try #require(g.call(59, s, 0o4000) == 0)
            #expect(g.load(a, as: UInt64.self) == 0x2_0000_0001)
            let child = mm_fork(g.m)!
            defer { mm_put(child) }
            try #require(g.call(64, 2, s, 8) == 8)
            g.store(a, UInt64.max)
            try #require(g.call(63, 1, s, 8) == 8)
            #expect(guestLoad(child, a, as: UInt64.self) == 0x2_0000_0001)
            #expect(g.load(a, as: UInt64.self) == 0x2_0000_0001)
            // The source and destination of this file write alias and overlap.
            #expect(user_write(g.m, s, "abcdefgh", 8) == 0)
            try #require(g.call(68, 0, s, 8, 16382) == 8)
            #expect(g.read(a, 10) == "ababcdefgh")
            #expect(guestLoad(child, s + 2, as: UInt64.self) == 0x6867_6665_6463_6261)
        }
    }
}
