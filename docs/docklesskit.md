# Run a container from a Swift app

Add the [`DocklessKit` product](../Package.swift) to your app to run a Linux
program without starting the Docker API server. Each container runs in a
separate engine process. SwiftPM links [FEXCore](x86.md) for x86 programs.

The app can use its own executable as the engine. Sign it with the
[`com.apple.security.hypervisor` entitlement](../signing/dockless.entitlements).
Call `Engine.runIfInvoked()` before starting threads or AppKit. The engine
installs its own sandbox, so `Container.start` rejects a sandboxed parent app.

## Import a root filesystem and run a command

Place a trusted `rootfs.tar.gz` in the working directory. The archive must
contain `/bin/uname`. Pass the SHA-256 digest of the **uncompressed tar**
as the only argument. Use 64 lowercase hex characters without a prefix.

```swift
import DocklessKit
import Foundation

Engine.runIfInvoked()

guard CommandLine.arguments.count == 2 else {
    throw DocklessError("Expected the root filesystem diff ID")
}
let digest = CommandLine.arguments[1]
let image = "store/chains/\(digest)"
for directory in ["store/chains", "store/upper"] {
    try FileManager.default.createDirectory(atPath: directory, withIntermediateDirectories: true)
}
try Layers.importLayer(parent: nil, blob: "rootfs.tar.gz", diffID: digest, out: image)

let config = Configuration(root: "store/upper", image: image, command: ["/bin/uname", "-m"])
let container = try Container.start(config)
FileHandle.standardOutput.write(container.output.readDataToEndOfFile())
exit(container.waitUntilExit())
```

The image is read-only. The container writes changes to `store/upper`. To mount a
project, declare `config` with `var` and set
`config.mounts = [.init(host: projectDir, guest: "/project")]` before starting.

[`Container`](../Sources/DocklessKit/Container.swift) exposes standard streams,
`signal(_:)` and synchronous or asynchronous waits. For commands that can produce
substantial output, drain stdout and stderr concurrently. Listening sockets use
the Mac's loopback interface. Registry pulls and [builds](builds.md) require
the server.
