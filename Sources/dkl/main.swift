// dkl: the dockless command line. The engine (libdockless, C) runs a container; this decides which.
import CDockless
import Foundation

let version = "0.1.0-dev"

func warn(_ s: String) { FileHandle.standardError.write(Data((s + "\n").utf8)) }

func usage(_ code: Int32) -> Int32 {
    warn(
        """
        dkl \(version): Linux arm64 containers on macOS, each in a VM with no kernel: dkl is their kernel

          dkl run [-t] [options] ROOTFS_DIR PATH [ARGS...]
                                       a program of a Linux root filesystem, as its container's first process
          dkl version
        """)
    return code
}

func dispatch(_ args: [String]) -> Int32 {
    guard args.count >= 2 else { return usage(2) }
    switch args[1] {
    case "run":  // the engine's entry: a container's first process, an exec
        var cargs = args.map { strdup($0) } + [nil]
        return dkl_main(Int32(args.count), &cargs)
    case "version", "--version":
        print("dkl \(version)")
        return 0
    case "help", "--help", "-h": return usage(0)
    default: return usage(2)
    }
}

exit(dispatch(CommandLine.arguments))
