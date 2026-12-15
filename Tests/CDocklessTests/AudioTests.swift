// Linux LP64 ALSA requests through the VM syscall layer. No host audio device or wall-clock waits.
import CDockless
import Darwin
import Testing

private func withCard(_ test: (GuestProcess) throws -> Void) throws {
    let box = Box()
    defer {
        dkl_test_snd_reset()
        withExtendedLifetime(box) {}
    }
    try #require(dkl_test_snd_install() == 0)
    try test(GuestProcess(box))
}

private extension GuestProcess {
    func sound(_ name: String) -> Int64 { call(56, atFdcwd, string("/dev/snd/" + name), 0o4002) }

    func pcm(_ op: UInt64, _ arg: UInt64 = 0) -> Int64 { call(29, 0, op | 0x4100, arg) }

    // 8 kHz mono, 16-frame periods, 64-frame ring
    func params(access: UInt32 = 3, format: UInt32 = 2, channels: UInt32 = 1) -> UInt64 {
        let a = alloc(608)
        for (i, bit) in [access, format, 0].enumerated() {
            host(a).storeBytes(of: UInt32(1) << bit, toByteOffset: 4 + 32 * i, as: UInt32.self)
        }
        for i in 0..<12 {
            let offset = 260 + 12 * i
            let fixed: UInt32? = [2: channels, 3: 8000, 5: 16, 9: 64][i]
            host(a).storeBytes(of: fixed ?? 0, toByteOffset: offset, as: UInt32.self)
            host(a).storeBytes(of: fixed ?? .max, toByteOffset: offset + 4, as: UInt32.self)
        }
        host(a).storeBytes(of: UInt32.max, toByteOffset: 512, as: UInt32.self)
        return a
    }

    func configurePCM(access: UInt32 = 3, format: UInt32 = 2, channels: UInt32 = 1) throws {
        let a = params(access: access, format: format, channels: channels)
        try #require(pcm(0xc260_0010, a) == 0)
        try #require(pcm(0xc260_0011, a) == 0)
        let sw = alloc(136)
        for (i, value) in [(16, 16), (32, 1), (40, 64)] {
            host(sw).storeBytes(of: UInt64(value), toByteOffset: i, as: UInt64.self)
        }
        try #require(pcm(0xc088_0013, sw) == 0)
        try #require(pcm(0x40) == 0)
    }

    func mapPCM(_ address: UInt64, _ offset: UInt64) throws {
        try #require(call(222, address, 16384, 3, 0x11, 0, offset) == -22)
        try #require(call(222, address, 4096, 3, 0x11, 0, offset) == Int64(address))
        try #require(fault_in(m, address, 1) == 0)
    }

    func ready(_ mask: Int32) -> Int16 {
        let p = u64(UInt64(mask) << 32)
        let n = call(73, p, 1, u64(0, 0), 0, 8)
        let result = load(p + 6, as: Int16.self)
        #expect(n == (result == 0 ? 0 : 1))
        return result
    }
}

extension Engine {
    @Suite(.serialized) struct AudioTests {
        @Test func discoveryAndOpens() throws {
            let b = Box()
            #expect(b.stat("/dev/snd") == nil)
            try withCard { g in
                try #require(g.sound("pcmC0D0p") == 0)
                let st = g.alloc(128)
                #expect(g.call(80, 0, st) == 0)
                #expect(g.load(st + 16, as: UInt32.self) == 0o20666)
                #expect(g.load(st + 32, as: UInt64.self) == 0x7410)
                #expect(g.sound("pcmC0D0p") == 1)
                let info = g.alloc(288)
                #expect(g.call(29, 1, 0x8120_4101, info) == 0)
                #expect(g.load(info + 4, as: UInt32.self) == 1)
                #expect(g.load(info + 204, as: UInt32.self) == 14)
                #expect(g.pcm(0x40) == -77)
                #expect(g.pcm(0xc260_0010, g.params(format: 5)) == -22)
                #expect(g.pcm(0xc260_0011, 1) == -14)
                #expect(g.pcm(0xc004_0011, info) == -25)
                for format: UInt32 in [2, 6, 10, 14] {
                    try g.configurePCM(format: format)
                    #expect(g.pcm(0x12) == 0)
                }
            }
            withExtendedLifetime(b) {}
        }

        @Test func delayPollMixerAndRecovery() throws {
            try withCard { g in
                try #require(g.sound("pcmC0D0p") == 0)
                try #require(g.sound("controlC0") == 1)
                let volume = g.alloc(1224)
                g.host(volume).storeBytes(of: UInt32(1), as: UInt32.self)
                g.host(volume + 72).storeBytes(of: Int64(50), as: Int64.self)
                #expect(g.call(29, 1, 0xc4c8_5513, volume) == 0)
                try g.configurePCM()
                let data = g.alloc(128)
                g.host(data).storeBytes(of: Int16(-2048), as: Int16.self)
                let x = g.u64(0, data, 64)
                try #require(g.pcm(0x4018_0050, x) == 0)
                #expect(g.load(x, as: UInt64.self) == 64)
                #expect(g.pcm(0x4018_0050, x) == -11)
                dkl_test_snd_advance(1_999_999)
                #expect(g.ready(POLLOUT) == 0)
                dkl_test_snd_advance(1)
                #expect(g.ready(POLLOUT) == POLLOUT)
                var samples = [Int16](repeating: 0, count: 64)
                #expect(dkl_test_snd_recording(&samples, 64) == 16)
                #expect(samples[0] == -1024)
                let delay = g.alloc(8)
                #expect(g.pcm(0x4004_0045, 1) == 0)
                dkl_test_snd_advance(500_000_000)
                #expect(g.pcm(0x8008_0021, delay) == 0)
                #expect(g.load(delay, as: UInt64.self) == 48)
                #expect(g.pcm(0x4004_0045) == 0)
                dkl_test_snd_advance(6_000_000)
                #expect(g.ready(POLLOUT) == POLLERR)
                #expect(g.pcm(0x4018_0050, x) == -32)
                #expect(g.pcm(0x40) == 0)
                #expect(g.pcm(0x4018_0050, x) == 0)
                #expect(g.pcm(0x44) == -11)
                dkl_test_snd_advance(8_000_000)
                #expect(g.pcm(0x44) == 0)
            }
        }

        @Test func mmapAndCloseDuringPlayback() throws {
            try withCard { g in
                try #require(g.sound("pcmC0D0p") == 0)
                let status: UInt64 = 0x2100_0000
                let control = status + 16384
                let data = control + 16384
                try g.mapPCM(status, 0x8000_0000)
                try g.mapPCM(control, 0x8100_0000)
                try g.configurePCM(access: 0, format: 14)
                try g.mapPCM(data, 0)
                var sample: Float = 0.25
                var appl: UInt64 = 48
                try #require(user_write(g.m, data, &sample, 4) == 0)
                try #require(user_write(g.m, control, &appl, 8) == 0)
                try #require(g.pcm(0x42) == 0)
                dkl_test_snd_advance(1_000_000)
                var state: UInt32 = 0
                var hw: UInt64 = 0
                #expect(user_read(g.m, status, &state, 4) == 0)
                #expect(state == 3)
                #expect(user_read(g.m, status + 8, &hw, 8) == 0)
                #expect(hw == 8)
                let sync = g.alloc(136)
                g.host(sync).storeBytes(of: UInt32(7), as: UInt32.self)
                #expect(g.pcm(0xc088_0023, sync) == 0)
                #expect(g.load(sync + 16, as: UInt64.self) == 8)
                #expect(g.load(sync + 72, as: UInt64.self) == 48)
                #expect(g.call(57, 0) == 0)
                dkl_test_snd_advance(10_000_000)
                var samples = [Int16](repeating: 0, count: 64)
                #expect(dkl_test_snd_recording(&samples, 64) == 8)
                #expect(samples[0] == 8192)
                #expect(user_read(g.m, status + 8, &hw, 8) == 0)
                #expect(hw == 8)
                for page in [data, control, status] { #expect(g.call(215, page, 4096) == 0) }
            }
        }

        @Test func planarRingAndStatus() throws {
            try withCard { g in
                try #require(g.sound("pcmC0D0p") == 0)
                try g.configurePCM(access: 4, format: 6, channels: 2)
                let left = g.alloc(64 * 4)
                let right = g.alloc(64 * 4)
                for i in 0..<64 {
                    g.host(left).storeBytes(of: Int32(i << 8), toByteOffset: i * 4, as: Int32.self)
                    g.host(right).storeBytes(of: Int32(-4194304), toByteOffset: i * 4, as: Int32.self)
                }
                let x = g.u64(0, g.u64(left, right), 48)
                try #require(g.pcm(0x4018_0052, x) == 0)
                dkl_test_snd_advance(4_000_000)
                let st = g.alloc(152)
                try #require(g.pcm(0x8098_0020, st) == 0)
                #expect(g.load(st, as: UInt32.self) == 3)
                #expect(g.load(st + 32, as: UInt64.self) == 4_000_000)
                #expect(g.load(st + 40, as: UInt64.self) == 48)
                #expect(g.load(st + 48, as: UInt64.self) == 32)
                #expect(g.load(st + 56, as: UInt64.self) == 16)
                #expect(g.load(st + 64, as: UInt64.self) == 48)
                try #require(g.pcm(0x4018_0052, x) == 0)
                dkl_test_snd_advance(7_000_000)
                var samples = [Int16](repeating: 0, count: 176)
                #expect(dkl_test_snd_recording(&samples, 176) == 176)
                for i in 0..<88 {
                    #expect(samples[2 * i] == Int16(i % 48))
                    #expect(samples[2 * i + 1] == -16384)
                }
                #expect(g.pcm(0x41) == 0)
                #expect(g.pcm(0x8098_0020, st) == 0)
                #expect(g.load(st + 56, as: UInt64.self) == 0)
                #expect(g.pcm(0x43) == 0)
                #expect(g.pcm(0x4018_0052, x) == -77)
            }
        }

        @Test func captureOverrun() throws {
            try withCard { g in
                try #require(g.sound("pcmC0D0c") == 0)
                try #require(g.sound("controlC0") == 1)
                try g.configurePCM()
                dkl_test_snd_input(-4096)
                let volume = g.alloc(1224)
                g.host(volume).storeBytes(of: UInt32(3), as: UInt32.self)
                g.host(volume + 72).storeBytes(of: Int64(25), as: Int64.self)
                #expect(g.call(29, 1, 0xc4c8_5513, volume) == 0)
                let samples = g.alloc(128)
                let x = g.u64(0, samples, 64)
                #expect(g.pcm(0x8018_0051, x) == -11)
                dkl_test_snd_advance(2_000_000)
                #expect(g.ready(POLLIN) == POLLIN)
                #expect(g.pcm(0x8018_0051, x) == 0)
                #expect(g.load(x, as: UInt64.self) == 16)
                #expect(g.load(samples, as: Int16.self) == -1024)
                g.host(volume).storeBytes(of: UInt32(4), as: UInt32.self)
                g.host(volume + 72).storeBytes(of: Int64(0), as: Int64.self)
                #expect(g.call(29, 1, 0xc4c8_5513, volume) == 0)
                dkl_test_snd_advance(2_000_000)
                #expect(g.pcm(0x8018_0051, x) == 0)
                #expect(g.load(samples, as: Int16.self) == 0)
                dkl_test_snd_advance(9_000_000)
                #expect(g.pcm(0x8018_0051, x) == -32)
                #expect(g.pcm(0x40) == 0)
                #expect(g.pcm(0x42) == 0)
                #expect(g.pcm(0x43) == 0)
            }
        }
    }
}
