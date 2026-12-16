// Linux attributes on plain host files shared with the engine (sys/identity.c).
import Darwin
import Foundation

enum GuestMetadata {
    private static let modeKey = "dev.tnayuki.dockless.mode"
    private static let ownerKey = "dev.tnayuki.dockless.owner"

    static func mode(_ path: String, _ st: stat) -> mode_t {
        var bytes = [UInt8](repeating: 0, count: 16)
        let n = getxattr(path, modeKey, &bytes, bytes.count - 1, 0, XATTR_NOFOLLOW)
        if n > 0, let recorded = mode_t(String(decoding: bytes.prefix(n), as: UTF8.self), radix: 8) {
            return recorded & 0o7777
        }
        return st.st_mode & 0o7777
    }

    static func setMode(_ path: String, _ mode: mode_t) -> Bool {
        let value = String(mode, radix: 8)
        return setxattr(path, modeKey, value, value.utf8.count, 0, XATTR_NOFOLLOW) == 0
    }

    static func setOwner(_ path: String, uid: Int, gid: Int) -> Bool {
        let value = "\(uid):\(gid)"
        return setxattr(path, ownerKey, value, value.utf8.count, 0, XATTR_NOFOLLOW) == 0
    }
}
