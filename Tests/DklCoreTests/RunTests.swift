// What a container's start takes from its root (Run.swift): its user, its working directory, its
// volumes.
import Darwin
import Foundation
import Testing

@testable import DklCore

@Suite(.serialized) struct RunHelperTests {
    init() { _ = TestEnv.home }

    @Test func usersPathsAndVolumes() throws {
        let root = TestEnv.dir("root")
        Store.mkdirs("\(root)/etc")
        try "root:x:0:0::/root:/bin/sh\n33:x:55:55::/n:/bin/sh\nweb:x:33:34::/var/www:/bin/sh\n".write(toFile: "\(root)/etc/passwd", atomically: true, encoding: .utf8)
        try "root:x:0:\nwww:x:50:\n".write(toFile: "\(root)/etc/group", atomically: true, encoding: .utf8)
        #expect(try Run.lookupUser(root, "web") == (33, 34, "/var/www"))
        #expect(try Run.lookupUser(root, "web:www") == (33, 50, "/var/www"))
        #expect(try Run.lookupUser(root, "1234:5") == (1234, 5, nil))
        #expect(try Run.lookupUser(root, "1234") == (1234, 0, nil))  // (a uid none has: gid 0)
        #expect(try Run.lookupUser(root, "33") == (33, 34, "/var/www"))  // (a number: a uid, not a user named so)
        #expect(try Run.lookupUser(root, "033") == (33, 34, "/var/www"))
        // a name none has: an error, as runc's, never root
        #expect(throws: (any Error).self) { try Run.lookupUser(root, "nosuch") }
        #expect(throws: (any Error).self) { try Run.lookupUser(root, "web:nosuch") }
        #expect(throws: (any Error).self) { try Run.lookupUser(root, "1000:nosuch") }
        // a working directory through a link is refused; one through plain directories is made
        symlink("/tmp", "\(root)/link")
        #expect(throws: (any Error).self) { try Run.workdir(root, "/link/x") }
        #expect(try Run.workdir(root, "/a/./b") == "\(root)/a/b")
        Store.mkdirs("\(root)/data")
        try "image data".write(toFile: "\(root)/data/f", atomically: true, encoding: .utf8)
        let name = "unit-vs-\(UUID().uuidString.prefix(6))"
        let host = try Run.volumeSource(name, guest: "/data", rootfs: root, startwd: "/")
        #expect((try? String(contentsOfFile: "\(host)/f", encoding: .utf8)) == "image data")  // a new volume starts as the image's copy
        #expect(try Run.volumeSource("./rel", guest: "/x", rootfs: root, startwd: "/here") == "/here/./rel")
        #expect(try Run.volumeSource("~/x", guest: "/x", rootfs: root, startwd: "/") == NSHomeDirectory() + "/x")
        #expect(throws: (any Error).self) { try Run.volumeSource("a/b", guest: "/x", rootfs: root, startwd: "/") }
        Store.rmrf(host)
    }
}
