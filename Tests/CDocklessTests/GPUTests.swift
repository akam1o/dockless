// Linux arm64 render-node calls, with only gfxstream and the VM's physical map replaced.
import CDockless
import Darwin
import Dispatch
import Testing

private let node = "/dev/dri/renderD128"
private let charNode = "/sys/dev/char/226:128"
private let device = charNode + "/device"

private func withGPU(on: Bool = true, box: Box = Box(), _ body: (GuestProcess) throws -> Void) throws {
    defer {
        dkl_test_gpu_reset()
        withExtendedLifetime(box) {}
    }
    try #require(dkl_test_gpu_install(on ? 1 : 0) == 0)
    try body(GuestProcess(box))
    dkl_test_gpu_drain()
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

    func blob(_ handle: UInt64 = 1, resource: UInt64? = nil, size: UInt64 = 56, bytes: UInt64 = 16384) throws {
        let arg = u64(2, 0, bytes, 0, 0, 0, 0)  // HOST3D
        try #require(drm(0x4a, size, arg) == 0)
        #expect(load(arg + 8, as: UInt64.self) == handle | ((resource ?? handle) << 32))
    }

    // PIPE_TEXTURE_2D, BGRA8, RENDER_TARGET, 4x2 with four bytes of row padding.
    func imageArgs(bytes: UInt64 = 16383) -> UInt64 {
        u64(0x1_0000_0002, 0x4_0000_0002, 0x1_0000_0002, 1, 0, 0, (20 << 32) | bytes)
    }

    func mapImage(bytes: UInt64 = 16383) throws {
        let arg = imageArgs(bytes: bytes)
        try #require(drm(0x44, 56, arg) == 0)
        try #require(load(arg + 40, as: UInt64.self) == 0x1_0000_0001)
        try #require(drm(0x48, 8, u64(1)) == 0)
        let map = u64(0, 1)
        try #require(drm(0x41, 16, map) == 0)
        let offset = load(map, as: UInt64.self)
        try #require(call(222, blobVA, bytes, 3, 0x11, 0, offset) == Int64(blobVA))
        try #require(fault_in(m, blobVA, 1) == 0)
    }

    func imageBox(offset: UInt64 = 8) -> UInt64 {
        // handle 1, (1,0,0), size (2,2,1), level 0
        u64(0x1_0000_0001, 0, 0x2_0000_0002, 1, offset, 0)
    }

    func mapBlob() -> Int64 { call(222, blobVA, blobBytes, 3, 0x11, 0, 1 << 32) }

    func checkAnonymousRAM() throws {
        try #require(call(222, blobVA, blobBytes, 3, 0x32, .max, 0) == Int64(blobVA))
        for off in chunkOffsets {
            try #require(fault_in(m, blobVA + off, 1) == 0)
            #expect(load(blobVA + off, as: UInt8.self) == 0)
            store(blobVA + off, UInt8(77))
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

    // Linux arm64 msghdr with a one-byte iovec and room for one SCM_RIGHTS record.
    func rightsMessage(_ control: UInt64) -> UInt64 {
        u64(0, 0, u64(alloc(1), 1), 1, control, 24, 0)
    }

    func merge(_ first: UInt64, _ second: UInt64, fd: UInt32) throws {
        let arg = u64(0x7269_6170, 0, 0, 0, second, 0)  // "pair"
        try #require(call(29, first, 0xc030_3e03, arg) == 0)
        try #require(load(arg + 36, as: UInt32.self) == fd)
    }

    func createSyncobj(_ handle: UInt32, signalled: Bool = false) throws {
        let arg = u64(signalled ? 1 << 32 : 0)
        try #require(drm(0xbf, 8, arg) == 0)
        try #require(load(arg, as: UInt32.self) == handle)
    }

    func waitSyncobj(_ handle: UInt64, point: UInt64? = nil, flags: UInt64 = 0) -> Int64 {
        let countFlags = 1 | (flags << 32)
        if let point { return drm(0xca, 48, u64(u64(handle), u64(point), 0, countFlags, 0, 0)) }
        return drm(0xc3, 40, u64(u64(handle), 0, countFlags, 0, 0))
    }

    func checkPoint(_ handle: UInt64, _ expected: UInt64, submitted: Bool = false) throws {
        let result = u64(.max)
        try #require(drm(0xcb, 24, u64(u64(handle), result, submitted ? 0x1_0000_0001 : 1)) == 0)
        #expect(load(result, as: UInt64.self) == expected)
    }

    func dmaSnapshot(_ dma: UInt64, flags: UInt64) throws -> UInt64 {
        let arg = u64(flags)
        try #require(call(29, dma, 0xc008_6202, arg) == 0)
        let fd = UInt64(load(arg + 4, as: UInt32.self))
        #expect(call(25, fd, 1) == 1)  // FD_CLOEXEC
        return fd
    }

    func checkDMA(_ dma: UInt64, ep: UInt64, events: UInt64) {
        let poll = u64(dma | (5 << 32), dma | (4 << 32))  // IN|OUT and OUT alone
        #expect(call(73, poll, 2, u64(0, 0), 0, 8) == Int64(events.nonzeroBitCount))
        #expect(load(poll + 6, as: UInt16.self) == events)
        #expect(load(poll + 14, as: UInt16.self) == events & 4)
        let r = u64(1 << dma)
        let w = u64(1 << dma)
        #expect(call(72, dma + 1, r, w, 0, u64(0, 0), 0) == Int64(events.nonzeroBitCount))
        #expect(load(r, as: UInt64.self) == (events & 1 == 0 ? 0 : 1 << dma))
        #expect(load(w, as: UInt64.self) == (events & 4 == 0 ? 0 : 1 << dma))
        let out = alloc(32)
        #expect(call(22, ep, out, 2, 0, 0, 8) == (events == 0 ? 0 : 1))
        if events != 0 {
            #expect(load(out, as: UInt32.self) == events)
            #expect(load(out + 8, as: UInt64.self) == 42)
        }
    }

    func checkSync(_ fd: UInt64, ready: Bool, count: UInt32 = 1) {
        let poll = u64(fd | (1 << 32))  // POLLIN, zero timeout
        #expect(call(73, poll, 1, u64(0, 0), 0, 8) == (ready ? 1 : 0))
        #expect(load(poll + 6, as: UInt16.self) & 1 == (ready ? 1 : 0))
        let info = alloc(56)
        #expect(call(29, fd, 0xc038_3e04, info) == 0)
        #expect(load(info + 32, as: Int32.self) == (ready ? 1 : 0))
        #expect(load(info + 40, as: UInt32.self) == count)
    }
}

extension Engine {
    @Suite(.serialized) struct GPUTests {
        @Test(arguments: [false, true]) func imageTransfers(remote: Bool) throws {
            let box = Box()
            defer {
                dkl_test_gpu_reset()
                withExtendedLifetime(box) {}
            }
            try #require((remote ? dkl_test_gpu_remote() : dkl_test_gpu_install(1)) == 0)
            let g = GuestProcess(box)
            try g.startGPU()
            try g.mapImage(bytes: 44)
            let pixels = try #require(dkl_test_gpu_image(1))
            var bytes = [UInt8](repeating: 77, count: 44)
            bytes[28] = 99
            try #require(user_write(g.m, blobVA, bytes, 44) == 0)
            let rect = g.imageBox()
            try #require(g.drm(0x47, 44, rect) == 0)
            #expect(pixels[4] == 77)
            #expect(pixels[20] == 99)
            #expect(pixels[12] == 0)
            pixels[4] = 42
            pixels[27] = 55
            pixels[16] = 33
            try #require(g.drm(0x46, 44, rect) == 0)
            try #require(user_read(g.m, blobVA, &bytes, 44) == 0)
            #expect(bytes[8] == 42)
            #expect(bytes[35] == 55)
            #expect(bytes[24] == 77)
            #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == 0)
            try #require(g.gemClose(1) == 0)
            dkl_test_gpu_drain()
            #expect(dkl_test_gpu_resources() == 1)
            try #require(g.call(215, blobVA, 4096) == 0)
            dkl_test_gpu_drain()
            #expect(dkl_test_gpu_resources() == 0)
        }

        @Test func imagePrime() throws {
            try withGPU { g in
                try g.startGPU()
                try g.mapImage()
                try #require(g.drm(0x2d, 12, g.u64(1, 0)) == 0)
                try #require(g.openNode() == 2)
                try #require(g.call(29, 2, 0xc010_644b, g.u64(1, g.u64(1, 3))) == 0)
                try #require(g.call(29, 2, 0xc00c_642e, g.u64(0, 1)) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_ATTACH) == 2)
                let info = g.u64(1, .max)
                try #require(g.call(29, 2, 0xc010_6445, info) == 0)
                #expect(g.load(info, as: UInt64.self) == 0x1_0000_0001)
                #expect(g.load(info + 8, as: UInt64.self) == 16383)  // size and blob_mem
                try g.exec(2, fd: 3)
                let wait = g.u64(0x1_0000_0001)
                #expect(g.call(29, 2, 0xc008_6448, wait) == -16)
                try #require(g.gemClose(1) == 0)
                try #require(g.call(57, 1) == 0)
                try #require(dkl_test_gpu_signal(1) == 1)
                try #require(g.call(29, 2, 0xc008_6448, wait) == 0)
                let pixels = try #require(dkl_test_gpu_image(1))
                pixels[4] = 88
                try #require(g.call(29, 2, 0xc02c_6446, g.imageBox(offset: 0)) == 0)
                #expect(g.load(blobVA + 4, as: UInt8.self) == 88)
            }
        }

        @Test func imageValidation() throws {
            try withGPU { g in
                try g.startGPU()
                #expect(g.drm(0x44, 56, g.imageArgs(bytes: 39)) == -22)
                #expect(g.drm(0x44, 56, g.imageArgs(bytes: 1 << 31)) == -12)
                dkl_test_gpu_fail(DKL_GPU_RESOURCE_CREATE, 1)
                #expect(g.drm(0x44, 56, g.imageArgs()) == -12)
                try #require(g.drm(0x44, 56, g.imageArgs()) == 0)
                #expect(g.drm(0x44, 56, g.imageArgs(bytes: 1 << 30)) == -12)
                #expect(g.drm(0x46, 44, g.imageBox(offset: 16356)) == -22)
                #expect(g.drm(0x47, 44, g.u64(1, 0, 0x1_ffff_ffff, 1, 0, 0)) == -22)
                #expect(g.drm(0x47, 44, g.u64(1, 0, 0x1_0000_0001, 1, 1 << 32, 0)) == -22)
                #expect(dkl_test_gpu_calls(DKL_GPU_TRANSFER) == 0)
                #expect(g.gemClose(1) == 0)
                #expect(g.drm(0x46, 44, g.imageBox()) == -2)
                dkl_test_gpu_drain()
                try g.blob()
                #expect(g.drm(0x46, 44, g.imageBox()) == -22)
            }
        }

        @Test func remoteProtocol() throws {
            let box = Box()
            defer {
                dkl_test_gpu_reset()
                withExtendedLifetime(box) {}
            }
            try #require(dkl_test_gpu_remote() == 0)
            do {
                let g = GuestProcess(box)
                try g.startGPU()
                let caps = g.alloc(4)
                try #require(g.drm(0x49, 24, g.u64(3, caps, 4)) == 0)
                #expect(g.read(caps, 4) == "test")
                try g.blob(bytes: blobBytes)
                try #require(g.mapBlob() == Int64(blobVA))
                let p = try #require(dkl_test_gpu_buffer(1))
                for off in chunkOffsets {
                    try #require(fault_in(g.m, blobVA + off, 1) == 0)
                    g.store(blobVA + off, UInt8(42))
                    #expect(p[Int(off)] == 42)
                }
                try g.exec(3, fd: 1)
                g.checkSync(1, ready: false)
                try #require(dkl_test_gpu_signal(1) == 1)
                // A round trip orders the callback before NOWAIT without taking a real vCPU.
                try #require(g.drm(0x49, 24, g.u64(3, caps, 4)) == 0)
                try #require(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == 0)
                g.checkSync(1, ready: true)
                #expect(g.gemClose(1) == 0)
            }
            dkl_test_gpu_drain()
            #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 1)
            #expect(dkl_test_gpu_resources() == 0)
            #expect(dkl_test_gpu_contexts() == 0)
        }

        @Test(arguments: [false, true]) func remoteDisconnect(timeout: Bool) throws {
            let box = Box()
            defer {
                dkl_test_gpu_reset()
                withExtendedLifetime(box) {}
            }
            try #require(dkl_test_gpu_remote() == 0)
            let g = GuestProcess(box)
            try g.startGPU()
            try g.blob(bytes: blobBytes)
            try #require(g.mapBlob() == Int64(blobVA))
            try #require(fault_in(g.m, blobVA, 1) == 0)
            let image = blobVA + blobBytes
            try #require(g.drm(0x44, 56, g.imageArgs()) == 0)
            try #require(g.call(222, image, 16383, 3, 0x11, 0, 2 << 32) == Int64(image))
            try #require(fault_in(g.m, image, 1) == 0)
            try g.exec(fd: 1)
            try g.exec(3, fd: 2)
            try g.exec(4, fd: 3)
            var callback = pollfd(fd: fd_host(g.p, 3), events: Int16(POLLIN), revents: 0)
            let arg = g.u64(0x4_0000_0002, g.u64(0), 0, 0, 0, 0, 0, 0)
            let done = DispatchSemaphore(value: 0)
            let result = Held<Int64>()
            dkl_test_gpu_block(DKL_GPU_SUBMIT, 1)
            DispatchQueue.global().async {
                result.value = g.drm(0x42, 64, arg)
                done.signal()
            }
            #expect(dkl_test_gpu_blocked() == 1)
            // Complete a different ring while the server is inside submit_cmd.
            #expect(dkl_test_gpu_signal(3) == 1)
            #expect(Darwin.poll(&callback, 1, 500) == 1)
            if !timeout { dkl_test_gpu_disconnect() }
            done.wait()
            dkl_test_gpu_unblock()
            #expect(result.value == -5)
            #expect(g.drm(0, 64, g.alloc(64)) == -5)
            let poll = g.u64(0x1_0000_0001, 0x1_0000_0002)
            #expect(g.call(73, poll, 2, g.u64(0, 0), 0, 8) == 2)
            g.store(blobVA, UInt8(71))
            #expect(g.load(blobVA, as: UInt8.self) == 71)
            g.store(image, UInt8(72))
            #expect(g.load(image, as: UInt8.self) == 72)
            #expect(g.call(215, blobVA, blobBytes + 16384) == 0)
        }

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
                for parent in ["/sys", "/sys/dev", "/sys/dev/char", "/sys/devices", "/sys/bus"] {
                    #expect(g.call(78, atFdcwd, g.string(parent), st, 256) == -22)  // realpath in an empty image
                }
                let slot = "0000:00:02.0"
                let pci = "/sys/devices/pci0000:00/" + slot
                let pciLink = "/sys/bus/pci/devices/" + slot
                let virtioLink = "/sys/bus/virtio/devices/virtio0"
                g.checkLink(charNode, "../../devices/pci0000:00/" + slot + "/virtio0/drm/renderD128")
                g.checkLink(device, "../..")
                g.checkLink(device + "/subsystem", "../../../../bus/virtio")
                g.checkLink(device + "/../subsystem", "../../../bus/pci")
                g.checkLink(pciLink, "../../../devices/pci0000:00/" + slot)
                g.checkLink(virtioLink, "../../../devices/pci0000:00/" + slot + "/virtio0")

                func contents(_ path: String) throws -> String {
                    try #require(g.call(56, atFdcwd, g.string(path), 0) == 0)
                    defer { g.call(57, 0) }
                    let n = g.call(63, 0, st, 256)
                    try #require(n >= 0)
                    return g.read(st, Int(n))
                }
                #expect(try contents(charNode + "/uevent").contains("DEVNAME=dri/renderD128\n"))
                #expect(try contents(device + "/drm/renderD128/dev") == "226:128\n")
                #expect(try contents(charNode + "/../renderD128/dev") == "226:128\n")
                #expect(try contents(device + "/uevent") == "DRIVER=virtio_gpu\nMODALIAS=virtio:d00000010v00001AF4\n")
                #expect(try contents(device + "/../uevent").contains("PCI_SLOT_NAME=" + slot + "\n"))
                #expect(g.call(79, atFdcwd, g.string(device + "/../../uevent"), st, 0) == -2)  // PCI root
                for (name, value) in [
                    ("vendor", "0x1af4"), ("device", "0x1050"), ("subsystem_vendor", "0x1af4"),
                    ("subsystem_device", "0x1100"), ("class", "0x038000"), ("revision", "0x01"),
                ] {
                    #expect(try contents(pci + "/" + name) == value + "\n")
                }
                #expect(try contents(pciLink + "/../../pci0000:00/" + slot + "/vendor") == "0x1af4\n")
                #expect(try contents(virtioLink + "/../device") == "0x1050\n")
                #expect(try contents(device + "/subsystem/../pci/devices/" + slot + "/revision") == "0x01\n")
                #expect(try contents(pci + "/subsystem/../virtio/devices/virtio0/../class") == "0x038000\n")
                #expect(g.call(79, atFdcwd, g.string(device + "/../vendor/.."), st, 0) == -20)
                let expanded = charNode + "/" + String(repeating: "x", count: 4060)
                #expect(g.call(79, atFdcwd, g.string(expanded), st, 0) == -36)

                for (dir, entry) in [("/sys/bus/pci/devices", slot), ("/dev/dri", "renderD128")] {
                    try #require(g.call(56, atFdcwd, g.string(dir), 0) == 0)
                    let n = g.call(61, 0, st, 256)
                    var names: [String] = []
                    var offset: UInt64 = 0
                    while offset < n {
                        let length = g.load(st + offset + 16, as: UInt16.self)
                        try #require(length >= 20)
                        names.append(guestString(g.m, st + offset + 19))
                        offset += UInt64(length)
                    }
                    #expect(names.sorted() == [".", "..", entry])
                    #expect(g.call(57, 0) == 0)
                }
                let viaLink = device + "/subsystem/../../../dev/dri/renderD128"
                #expect(g.call(79, atFdcwd, g.string(viaLink), st, 0) == 0)
                g.checkNode(st)
                #expect(g.call(79, atFdcwd, g.string("/dev/dri/../null"), st, 0) == 0)
                #expect(g.load(st + 32, as: UInt64.self) == 0x103)
            }
        }

        @Test func imageSysfs() throws {
            let box = Box()
            box.dir("/sys/bus/platform")
            box.file("/sys/bus/platform/name", "image")
            box.dir("/sys/devices/pci0000:01")
            box.file("/sys/devices/pci0000:01/name", "image")
            try withGPU(box: box) { g in
                let buf = g.alloc(8)
                for path in [device + "/subsystem/../platform/name", "/sys/devices/pci0000:01/name"] {
                    try #require(g.call(56, atFdcwd, g.string(path), 0) == 0)
                    #expect(g.call(63, 0, buf, 8) == 5)
                    #expect(g.read(buf, 5) == "image")
                    #expect(g.call(57, 0) == 0)
                }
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
                g.store(end, UInt32(2))
                #expect(g.drm(0x45, 32, end) == 0)
                #expect(g.load(end + 4, as: UInt32.self) == 2)
                #expect(g.drm(0xff, 0, 0) == -25)
            }
        }

        @Test func blobBudget() throws {
            try withGPU { g in
                try g.startGPU()
                // The fake renderer allocates no pages until mmap.
                try g.blob(bytes: 1 << 31)
                try g.blob(2, bytes: 1 << 31)
                for bytes: UInt64 in [1, .max] {
                    #expect(g.drm(0x4a, 56, g.u64(2, 0, bytes, 0, 0, 0, 0)) == -12)
                }
                #expect(dkl_test_gpu_calls(DKL_GPU_CREATE_BLOB) == 2)
                #expect(g.gemClose(1) == 0)
                dkl_test_gpu_drain()
                try g.blob(bytes: 1 << 31)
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
                g.store(va, UInt8(42))
                #expect(host[0] == 42)
                #expect(g.gemClose(1) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_DETACH) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                try #require(dkl_test_gpu_resources() == 1)
                host[1] = 99
                #expect(g.load(va + 1, as: UInt8.self) == 99)
                #expect(g.call(215, va, 16384) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
                #expect(dkl_test_gpu_resources() == 0)
                #expect(g.gemClose(1) == -22)
            }
        }

        @Test func blobHeldDuringRead() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob(bytes: blobBytes)
                try #require(g.mapBlob() == Int64(blobVA))
                try #require(g.gemClose(1) == 0)
                try #require(g.call(57, 0) == 0)
                try whileReading(g, at: blobVA + 16380) {
                    #expect(vm_mmap(g.m, blobVA, blobBytes, 3, 0x32, -1, 0) == Int64(blobVA))
                    g.store(blobVA + 16380, UInt64(42))
                    dkl_test_gpu_drain()
                    #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 0)
                    #expect(dkl_test_gpu_resources() == 1)
                }
                dkl_test_gpu_drain()
                #expect(g.load(blobVA + 16380, as: UInt64.self) == 42)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 1)
                #expect(dkl_test_gpu_resources() == 0)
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
                            g.store(blobVA + off, UInt8(42))
                            #expect(host[Int(off)] == 42)
                            host[Int(off) + 1] = 99
                            #expect(g.load(blobVA + off + 1, as: UInt8.self) == 99)
                        }
                        #expect(g.call(215, blobVA, blobBytes) == 0)
                        #expect(dkl_test_chunks_in_use() == used)
                        #expect(g.gemClose(1) == 0)
                        dkl_test_gpu_drain()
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
                dkl_test_gpu_drain()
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
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_UNMAP) == 2)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func primeSharing() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                let blob = g.u64(0x6_0000_0002, 0, blobBytes, 0, 0, 0, 0)  // SHAREABLE | CROSS_DEVICE
                try #require(g.drm(0x4a, 56, blob) == 0)
                try #require(g.load(blob + 8, as: UInt64.self) == 0x2_0000_0002)
                try #require(g.gemClose(1) == 0)
                dkl_test_gpu_drain()
                let baseline = dkl_test_gpu_calls(DKL_GPU_UNREF)
                let export = g.u64(2 | (0o2000002 << 32), 0)
                try #require(g.drm(0x2d, 12, export) == 0)
                try #require(g.load(export + 8, as: UInt32.self) == 1)
                #expect(g.call(25, 1, 1) == 1)
                #expect(g.call(25, 1, 3) & 3 == 2)
                g.checkLink("/proc/self/fd/1", "/dmabuf:")
                #expect(g.call(62, 1, 0, 2) == Int64(blobBytes))
                #expect(g.call(62, 1, 0, 0) == 0)
                #expect(g.call(62, 1, 0, 1) == -22)
                #expect(g.call(62, 1, 1, 0) == -22)
                let st = g.alloc(128)
                try #require(g.call(80, 1, st) == 0)
                #expect(g.load(st + 16, as: UInt32.self) == 0o600)
                #expect(g.load(st + 48, as: UInt64.self) == blobBytes)
                let inode = g.load(st + 8, as: UInt64.self)
                try #require(g.drm(0x2d, 12, g.u64(2, 0)) == 0)
                #expect(g.call(25, 2, 1) == 0)
                try #require(g.call(80, 2, st) == 0)
                #expect(g.load(st + 8, as: UInt64.self) == inode)
                try #require(g.call(57, 2) == 0)

                try #require(g.openNode() == 2)
                try #require(g.call(29, 2, 0xc010_644b, g.u64(1, g.u64(1, 3))) == 0)
                for fd: UInt64 in [0, 2, 2] {
                    let arg = g.u64(0, 1)
                    try #require(g.call(29, fd, 0xc00c_642e, arg) == 0)
                    let handle: UInt64 = fd == 0 ? 2 : 1
                    #expect(g.load(arg, as: UInt32.self) == UInt32(handle))
                    let info = g.u64(handle, 0)
                    try #require(g.call(29, fd, 0xc010_6445, info) == 0)
                    #expect(g.load(info + 4, as: UInt32.self) == 2)
                    #expect(g.load(info + 8, as: UInt64.self) == blobBytes | (2 << 32))
                }
                #expect(dkl_test_gpu_calls(DKL_GPU_ATTACH) == 1)
                #expect(g.call(29, 2, 0xc010_6445, g.u64(2, 0)) == -2)
                let map = g.u64(0, 1)
                try #require(g.call(29, 2, 0xc010_6441, map) == 0)
                let offset = g.load(map, as: UInt64.self)
                #expect(offset == 1 << 32)
                let aliases: [(UInt64, UInt64)] = [(0, 2 << 32), (2, offset), (1, 0)]
                for (index, alias) in aliases.enumerated() {
                    let va = blobVA + UInt64(index) * blobBytes
                    try #require(g.call(222, va, blobBytes, 3, 0x11, alias.0, alias.1) == Int64(va))
                    try #require(fault_in(g.m, va, 1) == 0)
                    g.store(va, UInt8(index + 1))
                    #expect(g.load(blobVA, as: UInt8.self) == UInt8(index + 1))
                }
                #expect(dkl_test_gpu_buffer(2)?[0] == 3)
                #expect(dkl_test_gpu_calls(DKL_GPU_MAP) == 1)
                #expect(g.call(215, blobVA, 3 * blobBytes) == 0)
                #expect(g.call(57, 0) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_contexts() == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == baseline)
                #expect(g.call(29, 2, 0x4008_6409, g.u64(1)) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == baseline)
                #expect(g.call(57, 1) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == baseline + 1)
                #expect(dkl_test_gpu_resources() == 0)
            }
        }

        @Test func primeMappingOutlivesFiles() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob(bytes: blobBytes)
                try #require(g.drm(0x2d, 12, g.u64(0x2_0000_0001, 0)) == 0)
                #expect(g.call(222, blobVA, 16384, 3, 0x11, 1, blobBytes) == -22)
                try #require(g.call(222, blobVA, 16384, 3, 0x11, 1, 16384) == Int64(blobVA))
                try #require(g.call(57, 0) == 0)
                try #require(g.call(57, 1) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_resources() == 1)
                try #require(fault_in(g.m, blobVA, 1) == 0)
                g.store(blobVA, UInt8(73))
                #expect(dkl_test_gpu_buffer(1)?[16384] == 73)
                try #require(g.call(215, blobVA, 16384) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func primeBusyAlias() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.blob(2)
                try #require(g.drm(0x2d, 12, g.u64(2, 0)) == 0)
                try #require(g.call(23, 1) == 2)
                try #require(g.call(57, 1) == 0)
                try #require(g.openNode() == 1)
                try #require(g.call(29, 1, 0xc010_644b, g.u64(1, g.u64(1, 3))) == 0)
                try #require(g.call(29, 1, 0xc00c_642e, g.u64(0, 2)) == 0)
                try #require(g.call(57, 2) == 0)
                // The second node submits local handle 1, which names global resource 2.
                let cmd = g.u64(0x4_0000_0002, g.u64(0), g.u64(1), 1, 0, 0, 0, 0)
                try #require(g.call(29, 1, 0xc040_6442, cmd) == 0)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0001)) == 0)
                #expect(g.drm(0x48, 8, g.u64(0x1_0000_0002)) == -16)
                try #require(g.call(57, 0) == 0)
                try #require(g.call(57, 1) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_resources() == 1)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(2, ready: true)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_resources() == 0)
            }
        }

        @Test func dmaExecSnapshot() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try #require(g.drm(0x2d, 12, g.u64(1, 0)) == 0)
                let empty = try g.dmaSnapshot(1, flags: 1)
                g.checkSync(empty, ready: true, count: 0)
                try g.exec(3, fd: 3)
                let first = try g.dmaSnapshot(1, flags: 1)
                g.checkSync(first, ready: false)
                try g.exec(3, fd: 5)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(first, ready: true)
                let second = try g.dmaSnapshot(1, flags: 3)
                g.checkSync(second, ready: false)
                try #require(g.call(57, 0) == 0)  // ring retires while dma-buf survives
                dkl_test_gpu_drain()
                g.checkSync(second, ready: true)
            }
        }

        @Test func dmaImplicitSync() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.blob(2)
                try #require(g.drm(0x2d, 12, g.u64(2, 0)) == 0)
                try #require(g.openNode() == 2)
                try #require(g.call(29, 2, 0xc00c_642e, g.u64(0, 1)) == 0)
                try #require(g.call(20, 0) == 3)
                try #require(g.call(21, 3, 1, 1, g.u64(5, 42)) == 0)
                g.checkDMA(1, ep: 3, events: 5)
                func checkWait(_ result: Int64) {
                    #expect(g.drm(0x48, 8, g.u64(0x1_0000_0002)) == result)
                    #expect(g.call(29, 2, 0xc008_6448, g.u64(0x1_0000_0001)) == result)
                }
                // Submit on BO 1 only, then import its fences onto BO 2.
                try g.exec(1, fd: 4)
                try g.exec(2, fd: 5)
                checkWait(0)
                try #require(g.call(29, 1, 0x4008_6203, g.u64(0x4_0000_0002)) == 0)
                checkWait(-16)
                g.checkDMA(1, ep: 3, events: 0)
                g.checkSync(4, ready: false)
                try #require(g.call(57, 4) == 0)
                try #require(g.call(29, 1, 0x4008_6203, g.u64(0x5_0000_0001)) == 0)
                let read = try g.dmaSnapshot(1, flags: 1)
                let write = try g.dmaSnapshot(1, flags: 2)
                g.checkSync(read, ready: false)
                g.checkSync(write, ready: false, count: 2)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(read, ready: true)
                g.checkSync(write, ready: false, count: 2)
                checkWait(-16)
                g.checkDMA(1, ep: 3, events: 1)
                try #require(g.call(21, 3, 3, 1, g.u64(4, 42)) == 0)  // EPOLLOUT only
                #expect(g.call(22, 3, g.alloc(16), 1, 0, 0, 8) == 0)
                try #require(dkl_test_gpu_signal(2) == 1)
                checkWait(0)
                g.checkSync(write, ready: true, count: 2)
                #expect(g.call(22, 3, g.alloc(16), 1, 0, 0, 8) == 1)
                try #require(g.call(21, 3, 3, 1, g.u64(5, 42)) == 0)
                g.checkDMA(1, ep: 3, events: 5)
            }
        }

        @Test func primeValidation() throws {
            try withGPU { g in
                try g.startGPU()
                #expect(g.drm(0x4a, 56, g.u64(0x8_0000_0002, 0, 16384, 0, 0, 0, 0)) == -22)
                try g.blob()
                #expect(g.drm(0x2d, 12, g.u64(2, 0)) == -2)
                #expect(g.drm(0x2d, 12, g.u64(0x1_0000_0001, 0)) == -22)
                #expect(g.drm(0x2e, 12, g.u64(0, 99)) == -9)
                try #require(g.drm(0x2d, 12, g.u64(1, 0)) == 0)
                try #require(dkl_test_gpu_empty_sync_file(g.p) == 2)
                try #require(g.call(56, atFdcwd, g.string(device + "/uevent"), 0) == 3)
                for fd: UInt64 in [2, 3] { #expect(g.drm(0x2e, 12, g.u64(0, fd)) == -22) }
                for flags: UInt64 in [0, 4, 5, 0xffff_ffff] {
                    #expect(g.call(29, 1, 0xc008_6202, g.u64(flags)) == -22)
                    #expect(g.call(29, 1, 0x4008_6203, g.u64(flags | (2 << 32))) == -22)
                }
                for fd: UInt64 in [0, 1, 3, 99] {
                    #expect(g.call(29, 1, 0x4008_6203, g.u64(3 | (fd << 32))) == -22)
                }
                #expect(g.call(29, 1, 0x4008_6203, g.u64(0x2_0000_0003)) == 0)
                for flags: UInt64 in [0, 4, 9, .max] { #expect(g.call(29, 1, 0x4008_6200, g.u64(flags)) == -22) }
                for flags: UInt64 in [1, 2, 3, 5, 6, 7] { #expect(g.call(29, 1, 0x4008_6200, g.u64(flags)) == 0) }
                #expect(g.call(63, 1, g.alloc(1), 1) == -22)
                #expect(g.call(64, 1, g.alloc(1), 1) == -22)
                #expect(g.call(29, 1, 0xc038_3e04, g.alloc(56)) == -25)
                #expect(g.call(29, 2, 0x4008_6200, g.u64(1)) == -25)
            }
        }

        @Test(arguments: [false, true]) func renderNodeRights(closeBeforeReceive: Bool) throws {
            try withGPU { g in
                try #require(g.openNode() == 0)
                let slot = dkl_test_gpu_slot(g.p, 0)
                try #require(slot >= 0)
                try #require(g.call(199, 1, 1, 0, g.alloc(8)) == 0)
                // DRI3Open sends a fresh render fd and closes the server's copy.
                let rights = g.u64(20, 0x1_0000_0001, 0)
                try #require(g.call(211, 1, g.rightsMessage(rights)) == 1)
                if closeBeforeReceive {
                    try #require(g.call(57, 0) == 0)
                    dkl_test_gpu_drain()
                }
                let control = g.alloc(24)
                try #require(g.call(212, 2, g.rightsMessage(control)) == 1)
                let fd = UInt64(g.load(control + 16, as: UInt32.self))
                if !closeBeforeReceive { try #require(g.call(57, 0) == 0) }
                let st = g.alloc(128)
                try #require(g.call(80, fd, st) == 0)
                g.checkNode(st)
                #expect(g.call(25, fd, 3) == 2)
                #expect(dkl_test_gpu_slot(g.p, Int32(fd)) == slot)
                #expect(g.call(29, fd, 0xc010_644b, g.u64(1, g.u64(1, 3))) == 0)
            }
        }

        @Test func discardedRenderNodeRights() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try #require(g.call(199, 1, 1, 0, g.alloc(8)) == 0)
                let rights = g.u64(20, 0x1_0000_0001, 0)
                try #require(g.call(211, 1, g.rightsMessage(rights)) == 1)
                try #require(g.call(57, 0) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_contexts() == 1)
                #expect(dkl_test_gpu_resources() == 1)
                try #require(g.call(57, 2) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_contexts() == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_DETACH) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func primeRights() throws {
            let box = Box()
            try withGPU(box: box) { receiver in
                try #require(receiver.call(199, 1, 2, 0, receiver.alloc(8)) == 0)
                do {
                    let sender = GuestProcess(box, pid: 7001, parent: receiver.p, forkedFrom: receiver.pid)
                    dkl_test_files_fork(sender.p, receiver.p)
                    try #require(sender.call(24, 0, 2, 0) == 2)
                    try #require(sender.call(57, 0) == 0)
                    try #require(sender.call(57, 1) == 0)
                    try #require(receiver.call(57, 0) == 0)
                    try sender.startGPU()
                    try sender.blob()
                    try #require(sender.drm(0x2d, 12, sender.u64(1 | (0o2000000 << 32), 0)) == 0)
                    let rights = sender.u64(20, 0x1_0000_0001, 1)
                    try #require(sender.call(211, 2, sender.rightsMessage(rights)) == 1)
                }
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_contexts() == 0)
                #expect(dkl_test_gpu_resources() == 1)
                try #require(receiver.openNode() == 0)
                let control = receiver.alloc(24)
                try #require(receiver.call(212, 1, receiver.rightsMessage(control)) == 1)
                try #require(receiver.load(control + 16, as: UInt32.self) == 2)
                let arg = receiver.u64(0, 2)
                try #require(receiver.drm(0x2e, 12, arg) == 0)
                #expect(receiver.load(arg, as: UInt32.self) == 1)
                #expect(receiver.call(57, 2) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_ATTACH) == 0)
                try #require(receiver.context(3) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_ATTACH) == 1)
                #expect(receiver.gemClose(1) == 0)
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }

        @Test func syncobjBinary() throws {
            try withGPU { g in
                try #require(g.openNode() == 0)
                for cap: UInt64 in [6, 0x13, 0x14] {
                    let arg = g.u64(cap, 0)
                    #expect(g.drm(0x0c, 16, arg) == 0)
                    #expect(g.load(arg + 8, as: UInt64.self) == 1)
                }
                let prime = g.u64(5, 0)
                #expect(g.drm(0x0c, 16, prime) == 0)
                #expect(g.load(prime + 8, as: UInt64.self) == 3)
                try g.createSyncobj(1)
                try g.createSyncobj(2, signalled: true)
                #expect(g.waitSyncobj(1) == -22)
                #expect(g.waitSyncobj(1, flags: 2) == -62)
                #expect(g.waitSyncobj(2) == 0)
                let pair = g.u64(0x2_0000_0001)
                let any = g.u64(pair, 0, 0x2_0000_0002, 0)
                #expect(g.drm(0xc3, 32, any) == 0)
                #expect(g.load(any + 24, as: UInt32.self) == 1)
                let all = g.u64(pair, 0, 0x3_0000_0002, 0, 0)
                #expect(g.drm(0xc3, 40, all) == -62)
                #expect(g.drm(0xc5, 16, g.u64(pair, 2)) == 0)
                #expect(g.drm(0xc3, 40, all) == 0)
                #expect(g.drm(0xc4, 16, g.u64(pair, 2)) == 0)
                #expect(g.waitSyncobj(2) == -22)
                #expect(g.drm(0xc0, 8, g.u64(1)) == 0)
                #expect(g.waitSyncobj(1) == -2)
                #expect(g.drm(0xc5, 16, g.u64(pair, 1025)) == -22)
                #expect(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_syncobjs() == 0)
            }
        }

        @Test func syncobjTimeline() throws {
            try withGPU { g in
                try g.startGPU()
                try g.createSyncobj(1)
                try g.createSyncobj(2)
                let one = g.u64(1)
                #expect(g.drm(0xcd, 24, g.u64(one, g.u64(5), 1)) == 0)
                try g.checkPoint(1, 5)
                #expect(g.waitSyncobj(1, point: 4) == 0)
                #expect(g.waitSyncobj(1, point: 6, flags: 2) == -62)
                #expect(g.waitSyncobj(1, point: 6, flags: 4) == -62)
                let out = g.u64(1, 9)
                let exec = g.u64(0x4_0000_0000, g.u64(0), 0, 0, 16 << 32, 1 << 32, 0, out)
                try #require(g.drm(0x42, 64, exec) == 0)
                try g.checkPoint(1, 5)
                try g.checkPoint(1, 9, submitted: true)
                #expect(g.waitSyncobj(1, point: 7, flags: 4) == 0)
                #expect(g.waitSyncobj(1, point: 9) == -62)
                #expect(g.drm(0xcc, 32, g.u64(0x2_0000_0001, 5, 0, 0)) == 0)
                #expect(g.waitSyncobj(2) == 0)
                #expect(g.drm(0xcc, 32, g.u64(0x2_0000_0001, 9, 0, 0)) == 0)
                #expect(g.waitSyncobj(2) == -62)
                #expect(g.drm(0xcc, 32, g.u64(0x1_0000_0002, 0, 12, 0)) == 0)
                try g.checkPoint(1, 12, submitted: true)
                try g.checkPoint(1, 5)
                try #require(dkl_test_gpu_signal(1) == 1)
                try g.checkPoint(1, 12)
                #expect(g.waitSyncobj(2) == 0)
            }
        }

        @Test func syncobjExec() throws {
            try withGPU { g in
                try g.startGPU()
                try g.createSyncobj(1, signalled: true)
                try g.createSyncobj(2)
                try g.createSyncobj(3)
                let input = g.u64(0x1_0000_0001, 0, .max)
                let output = g.u64(2, 0, .max, 3, 42, .max)
                let arg = g.u64(0x4_0000_0002, g.u64(0), 0, 0, 24 << 32, 0x2_0000_0001, input, output)
                dkl_test_gpu_fail(DKL_GPU_SUBMIT, 1)
                #expect(g.drm(0x42, 64, arg) == -22)
                #expect(g.waitSyncobj(1) == 0)
                #expect(g.waitSyncobj(2) == -22)
                try #require(g.drm(0x42, 64, arg) == 0)
                #expect(g.waitSyncobj(1) == -22)
                #expect(g.waitSyncobj(2) == -62)
                #expect(g.waitSyncobj(3, point: 42) == -62)
                #expect(g.drm(0xc2, 16, g.u64(0x1_0000_0001, 1)) == 0)
                #expect(g.waitSyncobj(1) == -62)
                let export = g.u64(0x1_0000_0003, 0)
                try #require(g.drm(0xc1, 16, export) == 0)
                try #require(g.load(export + 8, as: UInt32.self) == 2)
                g.checkSync(2, ready: false)
                #expect(g.drm(0xc4, 16, g.u64(g.u64(3), 1)) == 0)
                try #require(dkl_test_gpu_signal(2) == 1)
                g.checkSync(2, ready: true)
                #expect(g.waitSyncobj(1) == 0)
                #expect(g.waitSyncobj(2) == 0)
                #expect(g.waitSyncobj(3) == -22)
            }
        }

        @Test func syncobjValidation() throws {
            try withGPU { g in
                try g.startGPU()
                try g.createSyncobj(1, signalled: true)
                let cmd = g.u64(0)
                func submit(_ input: UInt64, _ output: UInt64, stride: UInt64 = 16) -> Int64 {
                    g.drm(0x42, 64, g.u64(0x4_0000_0000, cmd, 0, 0, stride << 32, 0x1_0000_0001, input, output))
                }
                let binary = g.u64(1, 0)
                #expect(submit(g.u64(1, 1), binary) == -22)
                #expect(submit(g.u64(0x2_0000_0001, 0), binary) == -22)
                #expect(submit(binary, g.u64(0x1_0000_0001, 0)) == -22)
                #expect(submit(binary, g.u64(99, 0)) == -2)
                #expect(submit(g.u64(99, 0), binary) == -2)
                #expect(dkl_test_gpu_calls(DKL_GPU_SUBMIT) == 0)
                #expect(submit(g.u64(1, 9), g.u64(1, 9), stride: 4) == 0)
                #expect(g.waitSyncobj(1) == -62)
                #expect(g.waitSyncobj(1, point: 9) == -22)
                try #require(dkl_test_gpu_signal(1) == 1)
                #expect(g.waitSyncobj(1) == 0)
            }
        }

        @Test func syncobjChain() throws {
            try withGPU { g in
                try g.startGPU()
                try g.createSyncobj(1)
                for ring: UInt64 in [1, 2] {
                    let out = g.u64(1, ring)
                    let arg = g.u64(0x4_0000_0004, g.u64(0), 0, 0, (16 << 32) | ring, 1 << 32, 0, out)
                    try #require(g.drm(0x42, 64, arg) == 0)
                }
                try #require(g.drm(0xc1, 16, g.u64(0x1_0000_0001, 0)) == 0)
                try #require(dkl_test_gpu_signal(2) == 1)
                try g.checkPoint(1, 0)
                g.checkSync(1, ready: false, count: 2)
                #expect(g.waitSyncobj(1, point: 2) == -62)
                try #require(dkl_test_gpu_signal(1) == 1)
                try g.checkPoint(1, 2)
                g.checkSync(1, ready: true, count: 2)
                #expect(g.waitSyncobj(1, point: 2) == 0)
            }
        }

        @Test func syncobjMissingFence() throws {
            try withGPU { g in
                try g.startGPU()
                try g.createSyncobj(1)
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                let arg = g.u64(0x4_0000_0000, g.u64(0), 0, 0, 16 << 32, 1 << 32, 0, g.u64(1, 0))
                try #require(g.drm(0x42, 64, arg) == 0)
                #expect(g.waitSyncobj(1) == -62)
                try #require(g.drm(0xc1, 16, g.u64(1, 0)) == 0)
                try #require(g.call(57, 0) == 0)
                dkl_test_gpu_drain()
                try #require(g.openNode() == 0)
                try #require(g.drm(0xc2, 16, g.u64(0, 1)) == 0)
                #expect(g.waitSyncobj(1) == 0)
            }
        }

        @Test func syncobjRights() throws {
            try withGPU { g in
                try #require(g.openNode() == 0)
                try g.createSyncobj(1, signalled: true)
                try #require(g.drm(0xc1, 16, g.u64(1, 0)) == 0)
                try #require(g.call(199, 1, 2, 0, g.alloc(8)) == 0)
                let rights = g.u64(20, 0x1_0000_0001, 1)
                try #require(g.call(211, 2, g.rightsMessage(rights)) == 1)
                try #require(g.call(57, 1) == 0)
                try #require(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_syncobjs() == 1)
                try #require(g.openNode() == 0)
                let control = g.alloc(24)
                try #require(g.call(212, 3, g.rightsMessage(control)) == 1)
                try #require(g.load(control + 16, as: UInt32.self) == 1)
                try #require(g.drm(0xc2, 16, g.u64(0, 1)) == 0)
                try #require(g.call(57, 1) == 0)
                #expect(g.waitSyncobj(1) == 0)
                try #require(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_syncobjs() == 0)
            }
        }

        @Test func syncobjSharing() throws {
            try withGPU { g in
                try #require(g.openNode() == 0)
                try g.createSyncobj(1)
                try #require(g.drm(0xc1, 16, g.u64(1, 0)) == 0)
                g.checkLink("/proc/self/fd/1", "anon_inode:syncobj")
                let st = g.alloc(128)
                #expect(g.call(80, 1, st) == 0)
                #expect(g.load(st + 16, as: UInt32.self) == 0o600)
                #expect(g.call(25, 1, 1) == 1)
                try #require(g.call(23, 1) == 2)
                try #require(g.call(57, 1) == 0)
                try #require(g.openNode() == 1)
                let imported = g.u64(0, 2)
                try #require(g.call(29, 1, 0xc010_64c2, imported) == 0)
                #expect(g.load(imported, as: UInt32.self) == 1)
                #expect(g.call(29, 1, 0xc010_64c5, g.u64(g.u64(1), 1)) == 0)
                #expect(g.waitSyncobj(1) == 0)
                #expect(g.call(57, 1) == 0)
                #expect(g.call(57, 0) == 0)
                #expect(dkl_test_gpu_syncobjs() == 1)
                try #require(g.openNode() == 0)
                #expect(g.waitSyncobj(1) == -2)
                #expect(g.drm(0xc2, 16, imported) == 0)
                #expect(g.waitSyncobj(1) == 0)
                #expect(g.call(57, 0) == 0)
                #expect(g.call(57, 2) == 0)
                #expect(dkl_test_gpu_syncobjs() == 0)
                #expect(dkl_test_gpu_fences() == 0)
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

        @Test func syncMerge() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(3, fd: 1)
                try g.exec(7, fd: 2)
                try g.merge(1, 2, fd: 3)
                #expect(g.call(25, 3, 1) == 1)  // F_GETFD
                g.checkSync(3, ready: false, count: 2)
                try #require(dkl_test_gpu_signal(2) == 1)
                g.checkSync(3, ready: false, count: 2)
                let entries = g.alloc(3 * 80)
                let info = g.u64(0, 0, 0, 0, 0, 3, entries)
                try #require(g.call(29, 3, 0xc038_3e04, info) == 0)
                #expect(g.read(info, 4) == "pair")
                #expect(g.load(info + 32, as: Int32.self) == 0)
                #expect(g.load(info + 40, as: UInt32.self) == 2)
                for i: UInt64 in 0...1 {
                    let entry = entries + 80 * i
                    #expect(g.read(entry, 12) == (i == 0 ? "ctx 1 ring 3" : "ctx 1 ring 7"))
                    #expect(g.read(entry + 32, 10) == "virtio_gpu")
                    #expect(g.load(entry + 64, as: Int32.self) == Int32(i))
                    #expect(g.load(entry + 68, as: UInt32.self) == 0)
                }
                try g.merge(2, 1, fd: 4)  // already signalled and pending
                g.checkSync(4, ready: false, count: 2)
                #expect(g.call(57, 1) == 0)
                #expect(g.call(57, 2) == 0)
                #expect(dkl_test_gpu_fences() == 2)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(3, ready: true, count: 2)
                g.checkSync(4, ready: true, count: 2)
                try g.merge(3, 4, fd: 1)
                g.checkSync(1, ready: true, count: 2)
                let input = g.u64(0x4_0000_0001, g.u64(0), 0, 3 << 32, 0, 0, 0, 0)
                #expect(g.drm(0x42, 64, input) == 0)
                #expect(dkl_test_gpu_calls(DKL_GPU_SUBMIT) == 3)
                for fd: UInt64 in [1, 3, 4] { #expect(g.call(57, fd) == 0) }
                #expect(dkl_test_gpu_fences() == 0)
            }
        }

        @Test func syncMergeTimeline() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(5, fd: 1)
                try g.merge(1, 1, fd: 2)
                try g.exec(5, fd: 3)
                try g.merge(3, 2, fd: 4)
                try #require(dkl_test_gpu_signal(1) == 1)
                g.checkSync(2, ready: true)
                g.checkSync(4, ready: false)
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                try g.exec(fd: 5)
                try g.merge(5, 4, fd: 6)
                g.checkSync(6, ready: false, count: 2)
                try #require(g.call(57, 0) == 0)  // retire both the slot and ring
                dkl_test_gpu_drain()
                g.checkSync(6, ready: true, count: 2)
            }
        }

        @Test func syncMergeErrors() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(1, fd: 1)
                try g.exec(2, fd: 2)
                for invalid: UInt64 in [1, 1 << 32] {
                    #expect(g.call(29, 1, 0xc030_3e03, g.u64(0, 0, 0, 0, 2, invalid)) == -22)
                }
                for fd: UInt64 in [0, 99] {
                    #expect(g.call(29, 1, 0xc030_3e03, g.u64(0, 0, 0, 0, fd, 0)) == -2)
                }
                try g.merge(1, 2, fd: 3)
                #expect(g.call(29, 3, 0xc038_3e04, g.u64(0, 0, 0, 0, 0, 1, g.alloc(80))) == -22)
                #expect(g.call(29, 3, 0xc038_3e04, g.u64(0, 0, 0, 0, 1 << 32, 0, 0)) == -22)
                #expect(g.call(29, 3, 0xc038_3e04, g.u64(0, 0, 0, 0, 0, 2, 0)) == -14)
                #expect(dkl_test_gpu_fences() == 3)
            }
        }

        @Test func emptySyncFile() throws {
            try withGPU { g in
                try g.startGPU()
                try #require(dkl_test_gpu_empty_sync_file(g.p) == 1)
                #expect(g.call(25, 1, 1) == 0)
                g.checkSync(1, ready: true, count: 0)
                try g.merge(1, 1, fd: 2)
                g.checkSync(2, ready: true, count: 0)
                #expect(g.call(57, 1) == 0)
                #expect(g.call(57, 2) == 0)
                #expect(dkl_test_gpu_fences() == 0)
            }
        }

        @Test func syncMergeLimit() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(0, fd: 1)
                for ring: UInt64 in 1...63 {
                    try g.exec(ring, fd: 2)
                    try g.merge(1, 2, fd: 3)
                    try #require(g.call(24, 3, 1, 0) == 1)  // replace the running union
                    try #require(g.call(57, 2) == 0)
                    try #require(g.call(57, 3) == 0)
                }
                try g.merge(1, 1, fd: 2)
                g.checkSync(2, ready: false, count: 64)
                try g.exec(64, fd: 3)
                #expect(g.call(29, 2, 0xc030_3e03, g.u64(0, 0, 0, 0, 3, 0)) == -12)
                #expect(dkl_test_gpu_fences() == 3)
            }
        }

        @Test func syncDuplicates() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try g.exec(fd: 1)
                try #require(g.call(23, 1) == 2)
                try #require(g.call(24, 1, 5, 0) == 5)
                try #require(g.call(25, 1, 0, 7) == 7)
                g.checkLink("/proc/self/fd/1", "anon_inode:sync_file")
                try #require(g.call(57, 1) == 0)
                let copies: [UInt64] = [2, 5, 7]
                for fd in copies { g.checkSync(fd, ready: false) }
                #expect(dkl_test_gpu_fences() == 1)
                try #require(dkl_test_gpu_signal(1) == 1)
                for fd in copies {
                    g.checkSync(fd, ready: true)
                    #expect(g.call(57, fd) == 0)
                }
                #expect(dkl_test_gpu_fences() == 0)
            }
        }

        @Test func syncReclamation() throws {
            try withGPU { g in
                try g.startGPU()
                let arg = g.u64(0x4_0000_0002, g.u64(0), 0, 0, 0, 0, 0, 0)
                // More submissions than MAXFENCE, without a callback or test-triggered reap.
                for _ in 0...1024 {
                    try #require(g.drm(0x42, 64, arg) == 0)
                    try #require(g.call(57, 1) == 0)
                }
                #expect(dkl_test_gpu_fences() == 0)

                try #require(g.drm(0x42, 64, arg) == 0)
                try #require(g.call(199, 1, 2, 0, g.alloc(8)) == 0)
                let rights = g.u64(20, 0x1_0000_0001, 1)
                try #require(g.call(211, 2, g.rightsMessage(rights)) == 1)
                try #require(g.call(57, 1) == 0)
                #expect(dkl_test_gpu_fences() == 1)
                try #require(g.call(57, 3) == 0)  // discard the message without receiving it
                #expect(dkl_test_gpu_fences() == 0)
            }
        }

        @Test func syncForkExec() throws {
            let box = Box()
            try withGPU(box: box) { g in
                try g.startGPU()
                try g.blob()
                try g.exec(fd: 1)
                try #require(g.call(23, 1) == 2)
                let child = GuestProcess(box, pid: 7001, parent: g.p, forkedFrom: g.pid)
                dkl_test_files_fork(child.p, g.p)
                #expect(g.call(57, 1) == 0)
                #expect(g.call(57, 2) == 0)
                child.checkSync(1, ready: false)
                dkl_test_files_exec(child.p)
                #expect(child.call(25, 1, 1) == -9)  // OUT has CLOEXEC
                child.checkSync(2, ready: false)
                try #require(dkl_test_gpu_signal(1) == 1)
                child.checkSync(2, ready: true)
                #expect(child.call(57, 2) == 0)
                #expect(dkl_test_gpu_fences() == 0)
            }
        }

        @Test(arguments: [false, true]) func syncRights(exitBeforeReceive: Bool) throws {
            let box = Box()
            try withGPU(box: box) { receiver in
                let pair = receiver.alloc(8)
                try #require(receiver.call(199, 1, 2, 0, pair) == 0)
                try #require(receiver.load(pair, as: UInt64.self) == 1 << 32)
                let control = receiver.alloc(24)
                let message = receiver.rightsMessage(control)
                do {
                    let sender = GuestProcess(box, pid: 7001, parent: receiver.p, forkedFrom: receiver.pid)
                    dkl_test_files_fork(sender.p, receiver.p)
                    try #require(sender.call(24, 0, 2, 0) == 2)
                    #expect(sender.call(57, 0) == 0)
                    #expect(sender.call(57, 1) == 0)
                    #expect(receiver.call(57, 0) == 0)
                    try receiver.startGPU()
                    try sender.startGPU()
                    try sender.blob()
                    try sender.exec(fd: 1)
                    let rights = sender.u64(20, 0x1_0000_0001, 1)
                    try #require(sender.call(211, 2, sender.rightsMessage(rights)) == 1)
                    if !exitBeforeReceive {
                        try #require(receiver.call(212, 1, message) == 1)
                        receiver.checkSync(2, ready: false)
                        try #require(sender.call(57, 1) == 0)
                    }
                }
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_contexts() == 1)
                try #require(dkl_test_gpu_fences() == 1)
                if exitBeforeReceive {
                    try #require(dkl_test_gpu_signal(1) == 1)
                    try #require(receiver.call(212, 1, message) == 1)
                }
                try #require(receiver.load(control + 16, as: UInt32.self) == 2)
                dkl_test_files_exec(receiver.p)
                receiver.checkLink("/proc/self/fd/2", "anon_inode:sync_file")
                receiver.checkSync(2, ready: exitBeforeReceive)
                if !exitBeforeReceive { try #require(dkl_test_gpu_signal(1) == 1) }
                receiver.checkSync(2, ready: true)
                let st = receiver.alloc(128)
                #expect(receiver.call(80, 2, st) == 0)
                #expect(receiver.load(st + 16, as: UInt32.self) == 0o600)
                #expect(receiver.load(st + 48, as: UInt64.self) == 0)
                let input = receiver.u64(0x4_0000_0001, receiver.u64(0), 0, 2 << 32, 0, 0, 0, 0)
                #expect(receiver.drm(0x42, 64, input) == 0)
                #expect(receiver.call(57, 2) == 0)
                #expect(dkl_test_gpu_fences() == 0)
            }
        }

        @Test func privateOutputFence() throws {
            let box = Box()
            try withGPU(box: box) { g in
                try g.startGPU()
                let child = GuestProcess(box, pid: 7001, parent: g.p, forkedFrom: g.pid)
                let arg = g.u64(0x4_0000_0006, g.u64(0), 0, 0, 3, 0, 0, 0)
                let done = DispatchSemaphore(value: 0)
                let result = Held<Int64>()
                dkl_test_gpu_block(DKL_GPU_SUBMIT, 1)
                DispatchQueue.global().async {
                    result.value = g.drm(0x42, 64, arg)
                    done.signal()
                }
                #expect(dkl_test_gpu_blocked() == 1)
                dkl_test_files_fork(child.p, g.p)
                dkl_test_gpu_unblock()
                done.wait()
                try #require(result.value == 0)
                #expect(g.load(arg + 28, as: UInt32.self) == 1)
                #expect(child.call(23, 0) == 1)  // no pipe or reservation inherited
                g.checkSync(1, ready: false)
            }
        }

        @Test func blockedDMAUnref() throws {
            try withGPU { g in
                try g.startGPU()
                try g.blob()
                try #require(g.drm(0x2d, 12, g.u64(1, 0)) == 0)
                try #require(g.gemClose(1) == 0)
                dkl_test_gpu_block(DKL_GPU_UNREF, 1)
                defer { dkl_test_gpu_unblock() }
                try #require(g.call(57, 1) == 0)
                try #require(dkl_test_gpu_blocked() == 1)
                try g.blob(resource: 2)  // the renderer still owns id 1
                try #require(g.call(23, 0) == 1)
                dkl_test_gpu_unblock()
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_resources() == 1)
            }
        }

        @Test(arguments: [false, true]) func blockedDestroy(exit: Bool) throws {
            let box = Box()
            try withGPU(box: box) { g in
                try g.startGPU()
                let slot = dkl_test_gpu_slot(g.p, 0)
                try #require(slot >= 0)
                try g.blob()
                try g.createSyncobj(1)
                try g.exec(3, fd: 1)
                dkl_test_gpu_block(DKL_GPU_CONTEXT_DESTROY, 1)
                defer { dkl_test_gpu_unblock() }
                if exit {
                    let child = GuestProcess(box, pid: 7001, parent: g.p, forkedFrom: g.pid)
                    dkl_test_files_fork(child.p, g.p)
                    try #require(g.call(57, 0) == 0)
                    dkl_test_proc_exit(child.p, 0, 0)
                } else {
                    try #require(g.call(57, 0) == 0)
                }
                try #require(dkl_test_gpu_blocked() == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_DETACH) == 1)
                #expect(dkl_test_gpu_syncobjs() == 0)
                g.checkSync(1, ready: false)

                let other = GuestProcess(box, pid: 7002, parent: g.p, forkedFrom: g.pid)
                for (index, guest) in [g, other].enumerated() {
                    try guest.startGPU()
                    #expect(dkl_test_gpu_slot(guest.p, 0) != slot)
                    try guest.blob(resource: UInt64(index + 2))
                    try guest.exec(3, fd: guest === g ? 2 : 1)
                    let dup = guest.call(23, 0)
                    try #require(dup >= 0)
                    try #require(guest.call(57, UInt64(dup)) == 0)
                    try #require(guest.call(57, 0) == 0)
                }
                dkl_test_files_fork(other.p, g.p)
                dkl_test_files_exec(other.p)
                g.checkSync(1, ready: false)
                #expect(dkl_test_gpu_calls(DKL_GPU_CONTEXT_DESTROY) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                #expect(dkl_test_gpu_contexts() == 3)
                dkl_test_gpu_unblock()
                dkl_test_gpu_drain()
                g.checkSync(1, ready: true)
                g.checkSync(2, ready: true)
                #expect(dkl_test_gpu_calls(DKL_GPU_DETACH) == 3)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 3)
                #expect(dkl_test_gpu_resources() == 0)
                #expect(dkl_test_gpu_contexts() == 0)
                try #require(g.openNode() == 0)
                #expect(dkl_test_gpu_slot(g.p, 0) == slot)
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
                dkl_test_gpu_drain()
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
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_CONTEXT_DESTROY) == 1)
                g.checkSync(1, ready: false)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                #expect(dkl_test_gpu_resources() == 1)
                #expect(dkl_test_gpu_signal(1) == 1)
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 0)
                g.checkSync(1, ready: true)  // FILE_INFO reaps
                dkl_test_gpu_drain()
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
                dkl_test_gpu_drain()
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
                dkl_test_gpu_drain()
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
                dkl_test_gpu_drain()
                g.checkSync(3, ready: true)
                try g.startGPU()  // reuse the retired node slot with a higher fence id
                dkl_test_gpu_fail(DKL_GPU_CREATE_FENCE, -2)
                try #require(g.drm(0x42, 64, arg) == 0)
                g.checkSync(4, ready: false)
                g.checkSync(3, ready: true)
                g.checkSync(1, ready: false)
                try g.merge(1, 4, fd: 5)  // both fallback points, each retired by its own submitter
                g.checkSync(5, ready: false, count: 2)
                #expect(dkl_test_gpu_resources() == 1)
                try #require(g.call(57, 2) == 0)
                dkl_test_gpu_drain()
                g.checkSync(1, ready: true)
                g.checkSync(4, ready: false)
                g.checkSync(5, ready: false, count: 2)
                try #require(g.call(57, 0) == 0)
                dkl_test_gpu_drain()
                g.checkSync(4, ready: true)
                g.checkSync(5, ready: true, count: 2)
                let byte = g.alloc(8)
                #expect(g.call(63, 5, byte, 1) == -22)  // no read on a sync file: its readiness stays
                #expect(g.call(64, 5, byte, 1) == -22)
                g.checkSync(5, ready: true, count: 2)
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
                dkl_test_gpu_drain()
                #expect(dkl_test_gpu_calls(DKL_GPU_UNREF) == 1)
            }
        }
    }
}
