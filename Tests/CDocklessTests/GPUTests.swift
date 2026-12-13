// Linux arm64 render-node calls, with only gfxstream and the VM's physical map replaced.
import CDockless
import Testing

private let node = "/dev/dri/renderD128"
private let device = "/sys/dev/char/226:128/device"

private func withGPU(on: Bool = true, _ body: (GuestProcess) throws -> Void) throws {
    let box = Box()
    defer {
        dkl_test_gpu_reset()
        withExtendedLifetime(box) {}
    }
    try #require(dkl_test_gpu_install(on ? 1 : 0) == 0)
    try body(GuestProcess(box))
    #expect(dkl_test_gpu_contexts() == 0)
    #expect(dkl_test_gpu_resources() == 0)
}

private let blobVA: UInt64 = 0x2000_0000
private let blobBytes: UInt64 = 3 * 16384
private let chunkOffsets: [UInt64] = [0, 16384, 32768]

private extension GuestProcess {
    func openNode(_ flags: UInt64 = 2) -> Int64 { call(56, atFdcwd, string(node), flags) }

    func checkNode(_ st: UInt64) {
        #expect(load(st + 16, as: UInt32.self) == 0o20666)
        #expect(load(st + 32, as: UInt64.self) == 0xe280)
    }

    func checkLink(_ path: String, _ target: String) {
        let buf = alloc(256)
        #expect(call(78, atFdcwd, string(path), buf, 256) == Int64(target.utf8.count))
        #expect(read(buf, target.utf8.count) == target)
    }

    // The first open in an empty guest fd table is fd 0.
    func drm(_ nr: UInt64, _ size: UInt64, _ arg: UInt64) -> Int64 {
        call(29, 0, 0xc000_6400 | (size << 16) | nr, arg)
    }

    func context(_ capset: UInt64) -> Int64 { drm(0x4b, 16, u64(1, u64(1, capset))) }

    func startGPU() throws {
        try #require(openNode() == 0)
        try #require(context(3) == 0)
    }

    func blob(_ handle: UInt64 = 1, size: UInt64 = 56, bytes: UInt64 = 16384) throws {
        let arg = u64(2, 0, bytes, 0, 0, 0, 0)  // HOST3D
        try #require(drm(0x4a, size, arg) == 0)
        #expect(load(arg + 8, as: UInt64.self) == handle | (handle << 32))
    }

    func mapBlob() -> Int64 { call(222, blobVA, blobBytes, 3, 0x11, 0, 1 << 32) }

    func checkAnonymousRAM() throws {
        try #require(call(222, blobVA, blobBytes, 3, 0x32, .max, 0) == Int64(blobVA))
        for off in chunkOffsets {
            try #require(fault_in(m, blobVA + off, 1) == 0)
            #expect(load(blobVA + off, as: UInt8.self) == 0)
            host(blobVA + off).storeBytes(of: UInt8(77), as: UInt8.self)
        }
        try #require(call(215, blobVA, blobBytes) == 0)
    }

    func gemClose(_ handle: UInt64) -> Int64 { call(29, 0, 0x4008_6409, u64(handle)) }

    // One command word, one BO, FENCE_FD_OUT and optionally RING_IDX.
    func exec(_ ring: UInt64? = nil, fd: UInt32) throws {
        let arg = u64(ring == nil ? 0x4_0000_0002 : 0x4_0000_0006, u64(0), u64(1), 1, ring ?? 0, 0, 0, 0)
        try #require(drm(0x42, 64, arg) == 0)
        try #require(load(arg + 28, as: UInt32.self) == fd)
    }

    func checkSync(_ fd: UInt64, ready: Bool) {
        let poll = u64(fd | (1 << 32))  // POLLIN, zero timeout
        #expect(call(73, poll, 1, u64(0, 0), 0, 8) == (ready ? 1 : 0))
        #expect(load(poll + 6, as: UInt16.self) & 1 == (ready ? 1 : 0))
        let info = alloc(56)
        #expect(call(29, fd, 0xc038_3e04, info) == 0)
        #expect(load(info + 32, as: Int32.self) == (ready ? 1 : 0))
        #expect(load(info + 40, as: UInt32.self) == 1)
    }
}

extension Engine {
    @Suite(.serialized) struct GPUTests {
        @Test func off() throws {
            try withGPU(on: false) { g in
                #expect(g.openNode() == -2)
                try #require(g.call(56, atFdcwd, g.string("/dev/null"), 2) == 0)
                #expect(g.drm(0, 64, g.alloc(64)) == -25)
            }
        }

        @Test func discovery() throws {
            try withGPU { g in
                let st = g.alloc(256)
                let path = g.string(node)
                #expect(g.call(79, atFdcwd, path, st, 0) == 0)
                g.checkNode(st)
                #expect(g.call(291, atFdcwd, path, 0, 0x7ff, st) == 0)
                #expect(g.load(st + 28, as: UInt16.self) == 0o20666)
                #expect(g.load(st + 128, as: UInt32.self) == 226)
                #expect(g.load(st + 132, as: UInt32.self) == 128)
                try #require(g.call(56, atFdcwd, g.string(device + "/uevent"), 0) == 0)
                #expect(g.call(63, 0, st, 18) == 18)
                #expect(g.read(st, 18) == "DRIVER=virtio_gpu\n")
                g.checkLink(device + "/subsystem", "../../../../bus/platform")
                let viaLink = device + "/subsystem/../../../dev/dri/renderD128"
                #expect(g.call(79, atFdcwd, g.string(viaLink), st, 0) == 0)
                g.checkNode(st)
                #expect(g.call(79, atFdcwd, g.string("/dev/dri/../null"), st, 0) == 0)
                #expect(g.load(st + 32, as: UInt64.self) == 0x103)
            }
        }

        @Test func openFlags() throws {
            try withGPU { g in
                try #require(g.openNode(0o2000002) == 0)
                #expect(g.call(25, 0, 1) == 1)
                #expect(g.call(25, 0, 3) == 2)
                #expect(g.openNode() == 1)
                #expect(g.call(25, 1, 1) == 0)
                #expect(g.openNode(0o300) == -17)
                #expect(g.openNode(0o40000) == -20)
                let st = g.alloc(128)
                #expect(g.call(80, 0, st) == 0)
                g.checkNode(st)
                g.checkLink("/proc/self/fd/0", node)
            }
        }

        @Test func ioctlSizes() throws {
            try withGPU { g in
                try #require(g.openNode() == 0)
                let buf = g.alloc(32)
                let version = g.u64(0, 0, 32, buf, 0, 0, 0, 0)
                #expect(g.drm(0, 64, version) == 0)
                #expect(g.load(version + 16, as: UInt64.self) == 10)
                #expect(g.read(buf, 10) == "virtio_gpu")
                for (i, value) in [1, 1, 1, 1, 0, 1, 8, 0, 0, 0].enumerated() {
                    let out = g.u64(.max)
                    #expect(g.drm(0x43, 16, g.u64(UInt64(i + 1), out)) == 0)
                    #expect(g.load(out, as: UInt32.self) == UInt32(value))
                }
                #expect(g.drm(0x43, 16, g.u64(99, buf)) == -22)
                #expect(g.drm(0x49, 24, g.u64(3, buf, 4)) == 0)
                #expect(g.read(buf, 4) == "test")
                #expect(g.context(2) == -22)
                #expect(g.context(3) == 0)
                #expect(g.context(3) == -17)
                #expect(dkl_test_gpu_calls(DKL_GPU_CONTEXT_CREATE) == 1)
                #expect(dkl_test_gpu_contexts() == 1)
                try g.blob(size: 48)
                try g.blob(2)
                // Only RESOURCE_INFO's 16 bytes fit at the end of GuestProcess's mapping.
                let end: UInt64 = 0x1010_0000 - 16
                try #require(fault_in(g.m, end, 1) == 0)
                g.host(end).storeBytes(of: UInt32(2), as: UInt32.self)
                #expect(g.drm(0x45, 32, end) == 0)
                #expect(g.load(end + 4, as: UInt32.self) == 2)
                #expect(g.drm(0xff, 0, 0) == -25)
            }
        }

        @Test func blobLifetime() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                let info = g.u64(1, 0)
                #expect(g.drm(0x45, 16, info) == 0)
                #expect(g.load(info + 4, as: UInt32.self) == 1)
                #expect(g.load(info + 8, as: UInt32.self) == 16384)
                #expect(g.load(info + 12, as: UInt32.self) == 2)
                let map = g.u64(0, 1)
                #expect(g.drm(0x41, 16, map) == 0)
                let offset = g.load(map, as: UInt64.self)
                #expect(offset == 1 << 32)
                let va: UInt64 = 0x2000_0000
                try #require(g.call(222, va, 16384, 3, 0x11, 0, offset) == Int64(va))
                #expect(dkl_test_gpu_calls(DKL_GPU_MAP) == 1)
                let host = try #require(dkl_test_gpu_buffer(1))
                #expect(addr(host) % 16384 == 0)
                try #require(fault_in(g.m, va, 1) == 0)
                g.host(va).storeBytes(of: UInt8(42), as: UInt8.self)
                #expect(host[0] == 42)
                #expect(g.gemClose(1) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_DETACH) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                try #require(dkl_test_gpu_resources() == 1)
                host[1] = 99
                #expect(g.load(va + 1, as: UInt8.self) == 99)
                #expect(g.call(215, va, 16384) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
                #expect(dkl_test_gpu_resources() == 0)
                #expect(g.gemClose(1) == -22)
            }
        }

        @Test func blobRollback() throws {
            for op in [DKL_GPU_MAP, DKL_GPU_CHUNK, DKL_GPU_VM_UNMAP, DKL_GPU_REMAP, DKL_GPU_VM_MAP] {
                for nth: Int32 in 1...(op == DKL_GPU_MAP ? 1 : 3) {
                    try withGPU { g in
                        try g.startGPU()
                        try g.blob(bytes: blobBytes)
                        // Populate page tables and seed the free list with three chunks.
                        try g.checkAnonymousRAM()
                        let used = dkl_test_chunks_in_use()
                        dkl_test_gpu_fail(op, nth)
                        try #require(g.mapBlob() == -12)
                        #expect(dkl_test_chunks_in_use() == used)
                        for off in chunkOffsets { #expect(fault_in(g.m, blobVA + off, 0) == -14) }
                        let undone: Int32 = op == DKL_GPU_MAP ? 0 : 1
                        #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == undone)
                        let buffer = dkl_test_gpu_buffer(1)
                        for off in chunkOffsets { buffer?[Int(off)] = 55 }
                        try g.checkAnonymousRAM()
                        if let buffer {
                            for off in chunkOffsets { #expect(buffer[Int(off)] == 55) }
                        }

                        try #require(g.mapBlob() == Int64(blobVA))
                        #expect(dkl_test_gpu_calls(DKL_GPU_MAP) == 2)
                        let host = try #require(dkl_test_gpu_buffer(1))
                        for off in chunkOffsets {
                            try #require(fault_in(g.m, blobVA + off, 1) == 0)
                            g.host(blobVA + off).storeBytes(of: UInt8(42), as: UInt8.self)
                            #expect(host[Int(off)] == 42)
                            host[Int(off) + 1] = 99
                            #expect(g.load(blobVA + off + 1, as: UInt8.self) == 99)
                        }
                        #expect(g.call(215, blobVA, blobBytes) == 0)
                        #expect(dkl_test_chunks_in_use() == used)
                        #expect(g.gemClose(1) == 0)
                        #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == undone + 1)
                        #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
                        #expect(dkl_test_gpu_resources() == 0)
                    }
                }
            }
        }

        @Test func blobRepeatedMappings() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob(bytes: blobBytes)
                try g.checkAnonymousRAM()
                let used = dkl_test_chunks_in_use()
                for _ in 0..<50 {
                    try #require(g.mapBlob() == Int64(blobVA))
                    for off in chunkOffsets { try #require(fault_in(g.m, blobVA + off, 1) == 0) }
                    #expect(g.call(215, blobVA, blobBytes) == 0)
                    #expect(dkl_test_chunks_in_use() == used)
                }
                #expect(dkl_test_gpu_calls(DKL_GPU_REMAP) == 150)
                #expect(dkl_test_gpu_calls(DKL_GPU_VM_UNMAP) == 300)
                #expect(dkl_test_gpu_calls(DKL_GPU_VM_MAP) == 300)
                // A failed conversion must leave the existing renderer mapping alone.
                dkl_test_gpu_fail(DKL_GPU_REMAP, 2)
                #expect(g.mapBlob() == -12)
                #expect(dkl_test_chunks_in_use() == used)
                #expect(dkl_test_gpu_calls(DKL_GPU_MAP) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 0)
                #expect(g.gemClose(1) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func blobRestoreFailure() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob(bytes: blobBytes)
                let used = dkl_test_chunks_in_use()
                dkl_test_gpu_fail(DKL_GPU_CHUNK, 3)
                dkl_test_gpu_fail(DKL_GPU_VM_MAP, 3)  // first RAM restore during rollback
                #expect(g.mapBlob() == -12)
                #expect(dkl_test_chunks_in_use() == used + 1)
                try #require(g.mapBlob() == Int64(blobVA))
                dkl_test_gpu_fail(DKL_GPU_VM_UNMAP, 2)  // second chunk during release
                #expect(g.call(215, blobVA, blobBytes) == 0)
                #expect(dkl_test_chunks_in_use() == used + 2)
                #expect(g.gemClose(1) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 2)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func fences() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                let wait = g.u64(0x1_0000_0001)  // handle 1, NOWAIT
                try g.exec(fd: 1)
                try g.exec(7, fd: 2)
                g.checkSync(1, ready: false)
                g.checkSync(2, ready: false)
                #expect(g.drm(0x48, 8, wait) == -16)
                try #require(dkl_test_gpu_signal(2) == 1)
                g.checkSync(2, ready: true)
                g.checkSync(1, ready: false)
                #expect(g.drm(0x48, 8, wait) == -16)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(1, ready: true)
                try #require(g.drm(0x48, 8, wait) == 0)
                // FENCE_FD_IN on the signalled global fence never parks.
                let input = g.u64(0x4_0000_0001, g.u64(0), 0, 1 << 32, 0, 0, 0, 0)
                #expect(g.drm(0x42, 64, input) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_SUBMIT) == 3)
                #expect(dkl_test_gpu_calls(DKL_GPU_CREATE_FENCE) == 2)
            }
        }

        @Test func lastClose() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(3, fd: 1)
                #expect(g.call(23, 0) == 2)  // dup
                #expect(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_CONTEXT_DESTROY) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                g.checkSync(1, ready: false)
                #expect(g.call(57, 2) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_CONTEXT_DESTROY) == 1)
                #expect(dkl_test_gpu_contexts() == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
                g.checkSync(1, ready: true)
            }
        }

        @Test func pendingGlobalFence() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(fd: 1)
                #expect(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_CONTEXT_DESTROY) == 1)
                g.checkSync(1, ready: false)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                #expect(dkl_test_gpu_resources() == 1)
                #expect(dkl_test_gpu_signal(1) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                g.checkSync(1, ready: true)  // FILE_INFO reaps
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
                #expect(dkl_test_gpu_resources() == 0)
            }
        }

        @Test func retryFence() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, 1)
                try g.exec(fd: 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_SUBMIT) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_CREATE_FENCE) == 2)
                g.checkSync(1, ready: false)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == -16)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(1, ready: true)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == 0)
            }
        }

        @Test func missingRingFence() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                try g.exec(7, fd: 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_CREATE_FENCE) == 2)
                #expect(dkl_test_gpu_signal(1) == 0)
                g.checkSync(1, ready: false)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == -16)
                #expect(g.gemClose(1) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                // Fence the same ring without referencing the closed BO.
                let arg = g.u64(0x4_0000_0006, g.u64(0), 0, 0, 7, 0, 0, 0)
                try #require(g.drm(0x42, 64, arg) == 0)
                g.checkSync(1, ready: false)
                try #require(dkl_test_gpu_signal(2) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                g.checkSync(1, ready: true)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func missingGlobalFence() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                try g.exec(fd: 1)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == -16)
                #expect(g.gemClose(1) == 0)
                g.checkSync(1, ready: false)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                #expect(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_contexts() == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
                #expect(dkl_test_gpu_resources() == 0)
                g.checkSync(1, ready: true)
            }
        }

        @Test func missingGlobalFenceIsolation() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                try g.exec(fd: 1)
                try #require(g.call(23, 0) == 2)  // keep the first context alive
                try #require(g.call(57, 0) == 0)
                try g.startGPU()
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                let arg = g.u64(0x4_0000_0002, g.u64(0), 0, 0, 0, 0, 0, 0)
                try #require(g.drm(0x42, 64, arg) == 0)
                try #require(g.call(57, 0) == 0)
                g.checkSync(3, ready: true)
                try g.startGPU()  // reuse the retired node slot with a higher fence id
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                try #require(g.drm(0x42, 64, arg) == 0)
                g.checkSync(4, ready: false)
                g.checkSync(3, ready: true)
                g.checkSync(1, ready: false)
                #expect(dkl_test_gpu_resources() == 1)
                try #require(g.call(57, 2) == 0)
                g.checkSync(1, ready: true)
                g.checkSync(4, ready: false)
                try #require(g.call(57, 0) == 0)
                g.checkSync(4, ready: true)
            }
        }

        @Test func failures() throws {
            try withGPU { g in
                try g.startGPU()
                dkl_test_gpu_fail(DKL_GPU_CREATE_BLOB, 1)
                #expect(g.drm(0x4a, 56, g.u64(2, 0, 16384, 0, 0, 0, 0)) == -22)
                #expect(dkl_test_gpu_resources() == 0)
                try g.blob()
                #expect(dkl_test_gpu_calls(DKL_GPU_CREATE_BLOB) == 2)
                #expect(dkl_test_gpu_resources() == 1)
                dkl_test_gpu_fail(DKL_GPU_SUBMIT, 1)
                let arg = g.u64(0x4_0000_0002, g.u64(0), g.u64(1), 1, 0, 0, 0, 0)
                #expect(g.drm(0x42, 64, arg) == -22)
                #expect(g.call(25, 1, 1) == -9)
                #expect(dkl_test_gpu_calls(DKL_GPU_CREATE_FENCE) == 0)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                try g.exec(fd: 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_SUBMIT) == 2)
                // A second rejection must preserve the pending point from the accepted submit.
                dkl_test_gpu_fail(DKL_GPU_SUBMIT, 1)
                #expect(g.drm(0x42, 64, arg) == -22)
                #expect(g.call(25, 2, 1) == -9)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == -16)
                #expect(dkl_test_gpu_signal(2) == 1)  // failed submit reserved id 1
                #expect(g.gemClose(1) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }
    }
}
