// swift-tools-version:6.0
// dockless: the engine (libdockless, CDockless) in C; for apps, the engine as a process of its own and
// images as layers (DocklessKit); the Docker Engine API server, its containers' monitors, pulls and
// builds (DklCore) in Swift, behind a thin dockless.
import PackageDescription

let package = Package(
    name: "dockless",
    platforms: [.macOS("26.0")],
    products: [
        .executable(name: "dockless", targets: ["dockless"]),
        // an app's containers (Sources/DocklessKit): its executable the engine too, or dockless beside it
        .library(name: "DocklessKit", targets: ["DocklessKit"]),
    ],
    dependencies: [
        .package(url: "https://github.com/apple/swift-nio.git", from: "2.85.0"),
        .package(url: "https://github.com/apple/swift-nio-http2.git", from: "1.38.0"),
        .package(url: "https://github.com/apple/swift-protobuf.git", from: "1.30.0"),
    ],
    targets: [
        // Zstandard's decompressor, vendored as released (Sources/CZstd/README.md): zstd image layers
        .target(
            name: "CZstd", exclude: ["LICENSE", "README.md"], publicHeadersPath: "include",
            cSettings: [.define("ZSTD_DISABLE_ASM", to: "1"), .define("ZSTD_LEGACY_SUPPORT", to: "0"), .define("DEBUGLEVEL", to: "0")]),
        .target(
            name: "CDockless", dependencies: ["CZstd"], publicHeadersPath: "include",
            // (no unsafe flags, which a package depended on by version may not have: internal.h quiets unused
            // static functions, and every global has an initializer, so none is a common symbol, as -fno-common had it)
            linkerSettings: [
                .linkedFramework("Hypervisor"), .linkedFramework("CoreServices"), .linkedLibrary("z"), .linkedLibrary("sqlite3"),
                .linkedLibrary("bz2"), .linkedLibrary("compression"),
            ]),
        // the engine spawned, a container started, signalled and waited for; images as layers
        .target(name: "DocklessKit", dependencies: ["CDockless"]),
        // the server (API/), the image store, pulls and builds
        .target(
            name: "DklCore",
            dependencies: [
                "CDockless", "DocklessKit",
                .product(name: "NIOCore", package: "swift-nio"),
                .product(name: "NIOPosix", package: "swift-nio"),
                .product(name: "NIOHTTP2", package: "swift-nio-http2"),
                .product(name: "NIOHPACK", package: "swift-nio-http2"),
                .product(name: "SwiftProtobuf", package: "swift-protobuf"),
            ]),
        .executableTarget(name: "dockless", dependencies: ["CDockless", "DklCore"]),
        .testTarget(name: "DklCoreTests", dependencies: ["DklCore", "CDockless", "DocklessKit"]),
        .testTarget(name: "DocklessKitTests", dependencies: ["DocklessKit"]),
        // the engine without a VM (include/dockless_testing.h): system calls, paths, conversions, memory
        .testTarget(name: "CDocklessTests", dependencies: ["CDockless"]),
        // dockless itself, on Linux programs: needs bin/dockless (make) and zig; make integration
        .testTarget(name: "IntegrationTests", dependencies: ["CDockless"], exclude: ["Guest"]),
    ],
    cLanguageStandard: .gnu11
)
