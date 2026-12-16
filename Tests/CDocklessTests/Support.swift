// What the engine's tests share: a container root of their own, and system calls made the way vm/
// passes them to sys/. Standalone sys/ calls take native addresses. GuestProcess uses guest pages.
import CDockless
import Foundation
import Testing

/// The engine's globals (the root, the mounts, the network, the process table) are process-wide: every
/// suite that touches them is nested in this one and runs one test at a time.
@Suite(.serialized) struct Engine {}

/// A container root and dockless's private directory in a new temporary directory, with sys/ reset onto them;
/// all of it removed when the box goes.
final class Box: @unchecked Sendable {  // (one test uses it at a time)
    let base: String
    let root: String
    let priv: String
    private var kept: [UnsafeMutableRawPointer] = []

    init() {
        // short: a unix socket's host path must fit 104 bytes
        var tmpl = Array("/tmp/dockless-unit-XXXXXX".utf8CString)
        let t = mkdtemp(&tmpl).map { String(cString: $0) } ?? "/tmp/dockless-unit-\(getpid())"
        var real = [CChar](repeating: 0, count: Int(PATH_MAX))
        base = realpath(t, &real) != nil ? str(real) : t  // the engine compares resolved spellings
        root = base + "/root"
        priv = base + "/priv"
        mkdir(root, 0o755)
        mkdir(priv, 0o700)
        dkl_test_reset(root, priv)
    }

    deinit {
        dkl_test_set_cwd(nil)
        for p in kept { free(p) }
        try? FileManager.default.removeItem(atPath: base)
    }

    func host(_ guest: String) -> String { root + guest }

    @discardableResult func file(_ guest: String, _ text: String = "", mode: mode_t = 0o644) -> String {
        let h = host(guest)
        FileManager.default.createFile(atPath: h, contents: Data(text.utf8))
        chmod(h, mode)
        return h
    }

    @discardableResult func dir(_ guest: String) -> String {
        let h = host(guest)
        try? FileManager.default.createDirectory(atPath: h, withIntermediateDirectories: true)
        return h
    }

    func link(_ guest: String, to target: String) { symlink(target, host(guest)) }

    func text(_ host: String) -> String? { try? String(contentsOfFile: host, encoding: .utf8) }

    /// a C string that lives as long as the box, as a guest address
    func c(_ s: String) -> UInt64 {
        let p = strdup(s)!
        kept.append(UnsafeMutableRawPointer(p))
        return UInt64(UInt(bitPattern: p))
    }

    /// zeroed memory that lives as long as the box
    func buf(_ n: Int) -> UnsafeMutableRawPointer {
        let p = calloc(1, n)!
        kept.append(p)
        return p
    }

    func resolve(_ guest: String, follow: Bool = true) -> (Int32, String) {
        var out = [CChar](repeating: 0, count: 4096)
        let r = sys_resolve(guest, &out, follow ? 1 : 0)
        return (r, str(out))
    }

    /// openat(AT_FDCWD, guest, flags, mode)
    func open(_ guest: String, _ flags: Int32 = 0, _ mode: UInt64 = 0o644) -> Int32 {
        Int32(truncatingIfNeeded: sys(56, atFdcwd, c(guest), UInt64(flags), mode))
    }

    /// newfstatat into Linux's struct stat
    func stat(_ guest: String, flags: UInt64 = 0) -> LinuxStat? {
        let b = buf(128)
        return sys(79, atFdcwd, c(guest), addr(b), flags) == 0 ? LinuxStat(b) : nil
    }
}

/// Linux's arm64 struct stat, read from its bytes
struct LinuxStat {
    let ino: UInt64
    let mode: UInt32
    let nlink: UInt32
    let uid: UInt32
    let gid: UInt32
    let size: Int64
    let mtime: Int64
    let mtimeNs: Int64
    let atime: Int64

    init(_ b: UnsafeRawPointer) {
        ino = b.load(fromByteOffset: 8, as: UInt64.self)
        mode = b.load(fromByteOffset: 16, as: UInt32.self)
        nlink = b.load(fromByteOffset: 20, as: UInt32.self)
        uid = b.load(fromByteOffset: 24, as: UInt32.self)
        gid = b.load(fromByteOffset: 28, as: UInt32.self)
        size = b.load(fromByteOffset: 48, as: Int64.self)
        atime = b.load(fromByteOffset: 72, as: Int64.self)
        mtime = b.load(fromByteOffset: 88, as: Int64.self)
        mtimeNs = b.load(fromByteOffset: 96, as: Int64.self)
    }
}

/// a system call as the guest makes it: its number and up to six registers
@discardableResult func sys(_ nr: Int32, _ a: UInt64...) -> Int64 {
    let r = a + [UInt64](repeating: 0, count: 6 - a.count)
    return dkl_test_syscall(nr, r[0], r[1], r[2], r[3], r[4], r[5])
}

func addr(_ p: UnsafeRawPointer?) -> UInt64 { UInt64(UInt(bitPattern: p)) }
func reg(_ v: Int32) -> UInt64 { UInt64(bitPattern: Int64(v)) }
let atFdcwd = reg(-100)

func cstring(_ p: UnsafeRawPointer, _ n: Int? = nil) -> String {
    if let n { return String(decoding: UnsafeRawBufferPointer(start: p, count: n), as: UTF8.self) }
    return String(cString: p.assumingMemoryBound(to: CChar.self))
}

func pipePair(nonblocking: Bool = false) -> (Int32, Int32) {
    var fds: [Int32] = [0, 0]
    pipe(&fds)
    if nonblocking {
        _ = fcntl(fds[0], F_SETFL, O_NONBLOCK)
        _ = fcntl(fds[1], F_SETFL, O_NONBLOCK)
    }
    return (fds[0], fds[1])
}

/// argv-style arrays for C, freed by the caller
func cArgs(_ s: [String]) -> [UnsafeMutablePointer<CChar>?] { s.map { strdup($0) } + [nil] }

/// a NUL-terminated C buffer as a string
func str(_ a: [CChar]) -> String { a.withUnsafeBufferPointer { String(cString: $0.baseAddress!) } }

/// a value another thread sets, read once that thread has said so
final class Held<T>: @unchecked Sendable { var value: T? }

/// runs body on a thread with the stack a VM task's thread has (vm/task.c: 1 MB), and waits for its result
func onTaskStack<T>(_ body: @escaping @Sendable () -> T) -> T {
    let result = Held<T>()
    let done = DispatchSemaphore(value: 0)
    let t = Thread {
        result.value = body()
        done.signal()
    }
    t.stackSize = 1 << 20
    t.start()
    done.wait()
    return result.value!
}

func isOpen(_ fd: Int32) -> Bool { fcntl(fd, F_GETFD) != -1 }

/// dockless's extended attributes on a file (the Mac may add its own)
func xattrNames(_ path: String) -> [String] {
    var b = [CChar](repeating: 0, count: 1024)
    let n = listxattr(path, &b, b.count, XATTR_NOFOLLOW)
    guard n > 0 else { return [] }
    let names = b[0..<n].split(separator: 0).map { String(decoding: $0.map { UInt8(bitPattern: $0) }, as: UTF8.self) }
    return names.filter { $0.hasPrefix("dev.tnayuki.dockless.") }
}

// The no-vCPU fixtures use the same checked copies as a task, including across a chunk boundary.
func guestStore<T: FixedWidthInteger>(_ m: OpaquePointer, _ va: UInt64, _ value: T) {
    let result = withUnsafeBytes(of: value) { user_write(m, va, $0.baseAddress, $0.count) }
    #expect(result == 0)
}

func guestLoad<T: FixedWidthInteger>(_ m: OpaquePointer, _ va: UInt64, as: T.Type) -> T {
    var value: T = 0
    let result = withUnsafeMutableBytes(of: &value) { user_read(m, va, $0.baseAddress, $0.count) }
    #expect(result == 0)
    return value
}

func guestString(_ m: OpaquePointer, _ va: UInt64) -> String {
    var buf = [CChar](repeating: 0, count: 4096)
    let r = user_str(m, va, &buf, 4096)
    #expect(r == 0)
    return r == 0 ? str(buf) : ""
}
