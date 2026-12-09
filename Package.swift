// swift-tools-version:6.0
// dockless: the engine (libdockless, CDockless) in C; the Docker Engine API server, its containers'
// monitors, pulls and builds (DklCore) in Swift, behind a thin dockless.
import PackageDescription

let package = Package(
    name: "dockless",
    platforms: [.macOS("26.0")],
    products: [.executable(name: "dockless", targets: ["dockless"])],
    targets: [
        .target(
            name: "CDockless", publicHeadersPath: "include",
            cSettings: [.unsafeFlags(["-Wno-unused-function", "-fno-common"])],
            linkerSettings: [.linkedFramework("Hypervisor"), .linkedFramework("CoreServices")]),
        // the server (API/), the image store, pulls and builds
        .target(name: "DklCore"),
        .executableTarget(name: "dockless", dependencies: ["CDockless", "DklCore"]),
        .testTarget(name: "DklCoreTests", dependencies: ["DklCore"]),
        // the engine without a VM (include/dockless_testing.h): system calls, paths, conversions, memory
        .testTarget(name: "CDocklessTests", dependencies: ["CDockless"]),
        // dockless itself, on Linux programs: needs bin/dockless (make) and zig; make integration
        .testTarget(name: "IntegrationTests", exclude: ["Guest"]),
    ],
    cLanguageStandard: .gnu11
)
