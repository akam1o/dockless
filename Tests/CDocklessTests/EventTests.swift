// eventfd, timerfd and epoll (sys/event.c), through sys_dispatch as the guest calls them.
import CDockless
import Foundation
import Testing

private func readable(_ fd: Int32, ms: Int32) -> Bool {
    var p = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
    return poll(&p, 1, ms) == 1
}

private func nowNs(_ clock: clockid_t) -> Int64 {
    var t = timespec()
    clock_gettime(clock, &t)
    return Int64(t.tv_sec) * 1_000_000_000 + Int64(t.tv_nsec)
}

extension Engine {
    @Suite struct EventTests {
        @Test func eventfdCounts() {
            let b = Box()
            let fd = Int32(sys(19, 0, 0o4000))  // EFD_NONBLOCK
            #expect(fd >= 0 && efd_index(fd) >= 0)
            defer { sys_close(fd) }
            let v = b.buf(8)
            #expect(sys(63, reg(fd), addr(v), 8) == -11)  // nothing yet: EAGAIN
            v.storeBytes(of: UInt64(5), as: UInt64.self)
            #expect(sys(64, reg(fd), addr(v), 8) == 8)
            #expect(sys(64, reg(fd), addr(v), 8) == 8)
            #expect(readable(fd, ms: 0))
            #expect(sys(63, reg(fd), addr(v), 8) == 8)
            #expect(v.load(as: UInt64.self) == 10)
            #expect(!readable(fd, ms: 0))  // drained with the count
            #expect(sys(64, reg(fd), addr(v), 4) == -22)
            #expect(sys(63, reg(fd), addr(v), 4) == -22)
            v.storeBytes(of: UInt64.max, as: UInt64.self)
            #expect(sys(64, reg(fd), addr(v), 8) == -22)
        }

        @Test func aSemaphoreGivesOneAtATime() {
            let b = Box()
            let fd = Int32(sys(19, 2, 1 | 0o4000 | 0o2000000))  // EFD_SEMAPHORE, an initial 2
            defer { sys_close(fd) }
            #expect(fcntl(fd, F_GETFD) & FD_CLOEXEC != 0)
            let v = b.buf(8)
            #expect(sys(63, reg(fd), addr(v), 8) == 8 && v.load(as: UInt64.self) == 1)
            #expect(sys(63, reg(fd), addr(v), 8) == 8 && v.load(as: UInt64.self) == 1)
            #expect(sys(63, reg(fd), addr(v), 8) == -11)
        }

        @Test func aBlockingReadWaitsForAWrite() {
            let b = Box()
            let fd = Int32(sys(19, 0, 0))
            defer { sys_close(fd) }
            let i = efd_index(fd)
            let got = Held<UInt64>()
            let done = DispatchSemaphore(value: 0)
            Thread {
                var v: UInt64 = 0
                _ = eventfd_read(i, &v, 8)
                got.value = v
                done.signal()
            }.start()
            usleep(10000)
            let v = b.buf(8)
            v.storeBytes(of: UInt64(3), as: UInt64.self)
            #expect(eventfd_write(i, v, 8) == 8)
            done.wait()
            #expect(got.value == 3)
        }

        @Test func closingFreesTheSlot() {
            let a = Int32(do_eventfd(0, 0))
            let i = efd_index(a)
            #expect(sys_close(a) == 0)
            #expect(efd_index(a) == -1 || efd_index(a) != i)
            let c = Int32(do_eventfd(0, 0))
            // the lowest free slot: that one again, or one below it that another test's eventfd left (freed as
            // a new one is made, once its pipe has no reader: sent and dropped)
            #expect(efd_index(c) >= 0 && efd_index(c) <= i)
            sys_close(c)
        }

        @Test func timerfdOneShot() {
            let b = Box()
            #expect(sys(85, 5, 0) == -22)  // no such clock
            #expect(sys(85, 1, 1) == -22)  // no such flag
            let fd = Int32(sys(85, 1, 0o4000))
            #expect(fd >= 0)
            defer { sys_close(fd) }
            let its = b.buf(32)
            let cur = b.buf(32)
            #expect(sys(87, reg(fd), addr(cur)) == 0)
            #expect(UnsafeRawBufferPointer(start: cur, count: 32).allSatisfy { $0 == 0 })  // disarmed
            its.storeBytes(of: Int64(20_000_000), toByteOffset: 24, as: Int64.self)  // value: 20 ms
            #expect(sys(86, reg(fd), 0, addr(its), 0) == 0)
            #expect(sys(87, reg(fd), addr(cur)) == 0)
            let left = cur.load(fromByteOffset: 24, as: Int64.self)
            #expect(left > 0 && left <= 20_000_000)
            #expect(readable(fd, ms: 2000))
            let v = b.buf(8)
            #expect(sys(63, reg(fd), addr(v), 8) == 8)
            #expect(v.load(as: UInt64.self) == 1)
            #expect(sys(63, reg(fd), addr(v), 8) == -11)
            #expect(sys(64, reg(fd), addr(v), 8) == -22)  // a timer is not written to
            its.storeBytes(of: Int64(1_000_000_000), toByteOffset: 24, as: Int64.self)  // bad nanoseconds
            #expect(sys(86, reg(fd), 0, addr(its), 0) == -22)
            let ev = Int32(sys(19, 0, 0))
            #expect(sys(86, reg(ev), 0, addr(its), 0) == -22)  // not a timer
            #expect(sys(87, reg(ev), addr(cur)) == -22)
            sys_close(ev)
        }

        @Test func aPeriodicTimerStartedInThePastCountsItsPeriods() {
            let b = Box()
            let fd = Int32(sys(85, 1, 0o4000))
            defer { sys_close(fd) }
            let its = b.buf(32)
            its.storeBytes(of: Int64(0), as: Int64.self)
            its.storeBytes(of: Int64(10_000_000), toByteOffset: 8, as: Int64.self)  // every 10 ms
            let start = nowNs(CLOCK_MONOTONIC) - 55_000_000  // since 55 ms ago (TFD_TIMER_ABSTIME)
            its.storeBytes(of: start / 1_000_000_000, toByteOffset: 16, as: Int64.self)
            its.storeBytes(of: start % 1_000_000_000, toByteOffset: 24, as: Int64.self)
            #expect(sys(86, reg(fd), 1, addr(its), 0) == 0)
            let v = b.buf(8)
            #expect(sys(63, reg(fd), addr(v), 8) == 8)
            #expect(v.load(as: UInt64.self) >= 6)
            // disarmed: the old setting comes back
            let old = b.buf(32)
            let zero = b.buf(32)
            #expect(sys(86, reg(fd), 0, addr(zero), addr(old)) == 0)
            #expect(old.load(fromByteOffset: 8, as: Int64.self) == 10_000_000)
            #expect(sys(63, reg(fd), addr(v), 8) == -11)
        }

        @Test func anAbsoluteWallClockDeadline() {
            let b = Box()
            let fd = Int32(sys(85, 0, 0o4000))  // CLOCK_REALTIME
            defer { sys_close(fd) }
            let at = nowNs(CLOCK_REALTIME) + 10_000_000
            let its = b.buf(32)
            its.storeBytes(of: at / 1_000_000_000, toByteOffset: 16, as: Int64.self)
            its.storeBytes(of: at % 1_000_000_000, toByteOffset: 24, as: Int64.self)
            #expect(sys(86, reg(fd), 1, addr(its), 0) == 0)
            #expect(readable(fd, ms: 2000))
        }

        // EPOLL_CTL_MOD changes the triggering of a direction already registered, both ways
        @Test func epollModChangesEdgeTriggering() {
            let b = Box()
            let ep = Int32(sys(20, 0))
            let (r, w) = pipePair()
            defer {
                close(ep)
                close(r)
                close(w)
            }
            _ = write(w, "a", 1)
            let ev = b.buf(16)
            let out = b.buf(16 * 8)
            ev.storeBytes(of: UInt32(1) | (1 << 31), as: UInt32.self)  // EPOLLIN | EPOLLET
            #expect(sys(21, reg(ep), 1, reg(r), addr(ev)) == 0)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 1)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 0)  // edge: once
            ev.storeBytes(of: UInt32(1), as: UInt32.self)  // level now
            #expect(sys(21, reg(ep), 3, reg(r), addr(ev)) == 0)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 1)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 1)  // still readable: again
            ev.storeBytes(of: UInt32(1) | (1 << 30), as: UInt32.self)  // EPOLLONESHOT
            #expect(sys(21, reg(ep), 3, reg(r), addr(ev)) == 0)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 1)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 0)
        }

        @Test func epollOnKqueue() {
            let b = Box()
            let ep = Int32(sys(20, 0o2000000))
            #expect(ep >= 0 && fcntl(ep, F_GETFD) & FD_CLOEXEC != 0)
            defer { close(ep) }
            let sv = b.buf(8)
            sys(199, 1, 1, 0, addr(sv))
            let (x, y) = (sv.load(as: Int32.self), sv.load(fromByteOffset: 4, as: Int32.self))
            let ev = b.buf(16)
            let out = b.buf(16 * 8)
            ev.storeBytes(of: UInt32(1), as: UInt32.self)  // EPOLLIN
            ev.storeBytes(of: UInt64(42), toByteOffset: 8, as: UInt64.self)
            #expect(sys(21, reg(ep), 1, reg(x), addr(ev)) == 0)  // ADD
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 0)  // nothing yet
            _ = write(y, "a", 1)
            #expect(sys(22, reg(ep), addr(out), 8, 100) == 1)
            #expect(out.load(as: UInt32.self) == 1)
            #expect(out.load(fromByteOffset: 8, as: UInt64.self) == 42)
            // readable and writable: one entry with both
            ev.storeBytes(of: UInt32(1 | 4), as: UInt32.self)
            #expect(sys(21, reg(ep), 3, reg(x), addr(ev)) == 0)  // MOD
            #expect(sys(22, reg(ep), addr(out), 8, 100) == 1)
            #expect(out.load(as: UInt32.self) == 1 | 4)
            // writable only, edge-triggered and one-shot
            ev.storeBytes(of: UInt32(4) | (1 << 31) | (1 << 30), as: UInt32.self)
            #expect(sys(21, reg(ep), 3, reg(x), addr(ev)) == 0)
            #expect(sys(22, reg(ep), addr(out), 8, 100) == 1)
            #expect(out.load(as: UInt32.self) == 4)
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 0)  // fired once
            ev.storeBytes(of: UInt32(1 | 0x2000), as: UInt32.self)  // EPOLLIN | EPOLLRDHUP
            #expect(sys(21, reg(ep), 3, reg(x), addr(ev)) == 0)
            close(y)
            #expect(sys(22, reg(ep), addr(out), 8, 100) == 1)
            #expect(out.load(as: UInt32.self) & 0x10 != 0)  // EPOLLHUP
            #expect(sys(21, reg(ep), 2, reg(x), 0) == 0)  // DEL
            #expect(sys(22, reg(ep), addr(out), 8, 0) == 0)
            ev.storeBytes(of: UInt32(0), as: UInt32.self)
            #expect(sys(21, reg(ep), 1, reg(x), addr(ev)) == 0)  // nothing asked for: nothing to add
            ev.storeBytes(of: UInt32(1), as: UInt32.self)
            #expect(sys(21, reg(ep), 1, 9999, addr(ev)) == -9)
            #expect(sys(22, reg(ep), addr(out), 1000, 0) == 0)  // (at most 256 at a time)
            #expect(sys(22, 9999, addr(out), 8, 0) == -9)
            close(x)
        }
    }
}
