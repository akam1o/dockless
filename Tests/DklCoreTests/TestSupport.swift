// What unit tests run on: a store of their own (a temporary directory, never ~/.dockless) and a
// stand-in for the engine, so the commands and the API server work end to end without a VM.
import Darwin
import DocklessKit
import Foundation

@testable import DklCore

enum TestEnv {
    // the store, set up once per test process before anything reads it
    static let home: String = {
        let d = FileManager.default.temporaryDirectory.appendingPathComponent("dockless-unit-\(getpid())").path
        try? FileManager.default.createDirectory(atPath: d, withIntermediateDirectories: true)
        chmod(d, 0o700)
        let real =
            realpath(d, nil).map { p -> String in
                defer { free(p) }
                return String(cString: p)
            } ?? d
        Store.homeOverride = real
        Run.selfOverride = engine(in: real)
        API.monitorLauncher = { spec in Thread.detachNewThread { _ = Monitor.main(spec) } }  // a monitor in a thread, not a process
        signal(SIGPIPE, SIG_IGN)
        atexit { if let h = Store.homeOverride { Store.rmrf(h) } }  // the store goes with the test process
        return real
    }()

    // The engine's stand-in: `run [options] ROOT ARGV...` runs ARGV on the Mac in the directory it is
    // started in (the container's working directory, inside its root), with the environment the
    // engine would have read from fd 3. Tests give containers commands that stay in that directory.
    // Signals written to its control fd go to the command. Anything but `run` fails, as a build here
    // would.
    static func engine(in dir: String) -> String {
        let path = "\(dir)/engine.sh"
        let script = """
            #!/bin/bash
            [ "$1" = run ] || { echo "stand-in engine: $1 is not run" >&2; exit 99; }
            shift
            env_fd=
            ctl=
            while [ $# -gt 0 ]; do
              case "$1" in
                -t|-it|-ti|-i|--shared-pids|--join-pids) shift ;;
                --env-fd) env_fd=$2; shift 2 ;;
                --control-fd) ctl=$2; shift 2 ;;
                --ids) export STANDIN_IDS=$2; shift 2 ;;  # (what a step can show: the ids it was given)
                -*) shift 2 ;;
                *) break ;;
              esac
            done
            shift  # the root
            if [ -n "$env_fd" ]; then
              while IFS= read -r -d '' kv || [ -n "$kv" ]; do export "$kv"; done <&"$env_fd"
              exec 3<&-
            fi
            [ -n "$ctl" ] || exec "$@"
            # the control fd: Linux signal numbers, a line each, for the command (as Mac signals).
            # The command keeps the container's stderr (fd 9 holds it); the script's own goes nowhere,
            # as bash tells of a job a signal ended ("Terminated: 15") on its stderr, which is the
            # container's log: the reader killed below, or the command if a signal ends it.
            exec 9>&2 2>/dev/null
            "$@" <&0 2>&9 9>&- &
            child=$!
            while read -r n <&"$ctl"; do
              case $n in 1) s=HUP ;; 2) s=INT ;; 3) s=QUIT ;; 10) s=USR1 ;; 12) s=USR2 ;; 15) s=TERM ;; 18) s=CONT ;; 28) s=WINCH ;; *) continue ;; esac
              kill -$s $child
            done </dev/null >/dev/null 9>&- &
            reader=$!
            wait $child
            rc=$?
            kill $reader 2>/dev/null
            exit $rc

            """
        try? script.write(toFile: path, atomically: true, encoding: .utf8)
        chmod(path, 0o755)
        return path
    }

    // an image in the store: one layer with these files (and a passwd and group), read in as a pulled
    // one's is, and an OCI config; its id (the reference's too: two images of the same alike are two)
    @discardableResult
    static func image(_ ref: String, files: [String: String] = [:], config: [String: Any] = [:]) -> String {
        _ = home
        let d = dir("layer")
        var all = ["etc/passwd": "root:x:0:0:root:/root:/bin/sh\napp:x:1000:1000:app:/home/app:/bin/sh\n", "etc/group": "root:x:0:\napp:x:1000:\n"]
        all.merge(files) { $1 }
        for (rel, text) in all {
            Store.mkdirs(("\(d)/\(rel)" as NSString).deletingLastPathComponent)
            try! text.write(toFile: "\(d)/\(rel)", atomically: true, encoding: .utf8)
        }
        let tar = "\(d).tar"
        _ = Store.lines(
            "/usr/bin/tar",
            ["--format", "pax", "--no-mac-metadata", "--no-xattrs", "-cf", tar, "-C", d] + ((try? FileManager.default.contentsOfDirectory(atPath: d)) ?? []).sorted())
        let diff = "sha256:" + Store.sha256(FileManager.default.contents(atPath: tar) ?? Data())
        // read in and made an image in one hold of the lock, as a pull does: a sweep meanwhile (another
        // suite's image removed) does not take the layer before the image names it
        return Store.withLayersLock(exclusive: false) {
            Store.mkdirs("\(Store.home)/chains")
            try! Layers.importLayer(parent: nil, blob: tar, diffID: diff, out: "\(Store.home)/chains/\(diff.dropFirst(7))")
            let cfg: [String: Any] = [
                "architecture": "arm64", "os": "linux", "created": "2026-01-02T03:04:05Z", "config": config,
                "rootfs": ["type": "layers", "diff_ids": [diff]],
            ]
            let data = try! JSONSerialization.data(withJSONObject: cfg, options: [.sortedKeys])
            let id = Store.sha256(data + Data(ref.utf8))
            let idir = "\(Store.home)/i/\(id)"
            Store.mkdirs(idir)
            try! "\(diff.dropFirst(7))\n".write(toFile: "\(idir)/chain", atomically: true, encoding: .utf8)
            try! data.write(to: URL(fileURLWithPath: "\(idir)/config.json"))
            Store.setRef(ref, id)
            return id
        }
    }

    // a fresh directory under the store
    static func dir(_ name: String) -> String {
        let d = "\(home)/t/\(name)-\(UUID().uuidString.prefix(8))"
        Store.mkdirs(d)
        return d
    }

    // until cond holds, or false after t seconds
    static func eventually(_ t: TimeInterval = 10, _ cond: () -> Bool) -> Bool {
        let end = Date().addingTimeInterval(t)
        while !cond() {
            if Date() > end { return false }
            usleep(20_000)
        }
        return true
    }
}
