// `dockless service install | uninstall | status`: dockless serve as a launchd agent started on demand. launchd
// holds the socket (~/.dockless/docker.sock) and starts `dockless serve --launchd` when a client connects;
// the server ends once idle. Nothing stays running but the containers themselves (their monitors are
// in sessions of their own, and launchd leaves them be: AbandonProcessGroup).
import Darwin
import Foundation

public enum Service {
    static let label = "dev.tnayuki.dockless"
    static var plist: String { "\(NSHomeDirectory())/Library/LaunchAgents/\(label).plist" }
    static var socket: String { "\(Store.home)/docker.sock" }
    static var domain: String { "gui/\(getuid())" }

    static func launchctl(_ args: [String]) -> (lines: [String], status: Int32) { Store.lines("/bin/launchctl", args) }

    // the path this dockless was run by, symlinks kept: Homebrew's bin/dockless outlives an upgrade, the
    // versioned directory it points into does not
    static var invokedPath: String {
        invokedPath(arg0: CommandLine.arguments[0], path: ProcessInfo.processInfo.environment["PATH"] ?? "", real: Run.selfPath)
    }

    static func invokedPath(arg0: String, path: String, real: String, cwd: String = FileManager.default.currentDirectoryPath) -> String {
        // launchd starts it from /, so a relative spelling (a PATH entry like `bin`) is made absolute
        func absolute(_ p: String) -> String { p.hasPrefix("/") ? p : "\(cwd)/\(p)" }
        let candidates = arg0.contains("/") ? [absolute(arg0)] : path.split(separator: ":").map { absolute("\($0)/\(arg0)") }
        for c in candidates {
            guard let r = realpath(c, nil) else { continue }
            defer { free(r) }
            if String(cString: r) == real { return c }  // as spelled: `..` after a symlink is not undone lexically
        }
        return real
    }

    public static func main(_ argv: [String]) throws -> Int32 {
        switch argv.first ?? "" {
        case "install":
            let exe = invokedPath
            var env: [String: String] = [:]
            if let h = ProcessInfo.processInfo.environment["DOCKLESS_HOME"] { env["DOCKLESS_HOME"] = h }
            if let t = ProcessInfo.processInfo.environment["DOCKLESS_TRANSLATE"] { env["DOCKLESS_TRANSLATE"] = t }  // the translator, for every container
            let p: [String: Any] = [
                "Label": label,
                "ProgramArguments": [exe, "serve", "--launchd"],
                "Sockets": ["Listeners": ["SockPathName": socket, "SockPathMode": 0o600]],
                "RunAtLoad": false,  // only when a client connects
                "AbandonProcessGroup": true,  // the containers' monitors outlive each server
                "StandardErrorPath": "\(Store.home)/serve.log",
                "EnvironmentVariables": env,
                "ProcessType": "Interactive",
            ]
            Store.mkdirs((plist as NSString).deletingLastPathComponent)
            let data = try PropertyListSerialization.data(fromPropertyList: p, format: .xml, options: 0)
            _ = launchctl(["bootout", "\(domain)/\(label)"])  // an earlier one, replaced
            var st = stat()
            if lstat(socket, &st) == 0 && (st.st_mode & S_IFMT) == S_IFSOCK { unlink(socket) }
            try data.write(to: URL(fileURLWithPath: plist), options: .atomic)
            let r = launchctl(["bootstrap", domain, plist])
            guard r.status == 0 else { throw Failure("launchctl bootstrap: \(r.lines.joined(separator: " "))") }
            print("dockless serve starts when a client connects to \(socket)")
            print("  docker context create dockless --docker host=unix://\(socket) && docker context use dockless")
            return 0
        case "uninstall":
            _ = launchctl(["bootout", "\(domain)/\(label)"])
            unlink(plist)
            var st = stat()
            if lstat(socket, &st) == 0 && (st.st_mode & S_IFMT) == S_IFSOCK { unlink(socket) }
            print("removed \(label)")
            return 0
        case "status":
            let r = launchctl(["print", "\(domain)/\(label)"])
            guard r.status == 0 else {
                print("not installed (dockless service install)")
                return 1
            }
            let state = r.lines.first { $0.trimmingCharacters(in: .whitespaces).hasPrefix("state = ") }?.trimmingCharacters(in: .whitespaces) ?? "state = ?"
            print("installed; \(state) (\(socket))")
            return 0
        default:
            throw Failure("service install | uninstall | status")
        }
    }
}
