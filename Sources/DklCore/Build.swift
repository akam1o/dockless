// Per-solve state shared by the LLB operations.
import CryptoKit
import Darwin
import DocklessKit
import Foundation

struct BuildStep {
    let write: @Sendable (Int, Data) -> Void
    let finish: (Bool) -> Void
    func callAsFunction(cached: Bool = false) { finish(cached) }
}

enum Build {
    // ordered variables: a later set replaces the value in place
    struct Vars {
        var keys: [String] = [], values: [String: String] = [:]
        subscript(_ k: String) -> String? {
            get { values[k] }
            set {
                if values[k] == nil { keys.append(k) }
                values[k] = newValue
            }
        }
    }

    struct Stage {
        var arch = "arm64"
        var pin = "build"
        var name = ""
        var root = ""
        var env = Vars(), args = Vars()
        var workdir = "", user = ""
        var entry: [String]?, cmd: [String]?, shell: [String]?
        var exposed: [String] = []  // "80/tcp"
        var labels: [(String, String)] = []
        var volumes: [String] = []
        var healthcheck: [String: Any]?  // as the config has it: Test, Interval, ...
        var stopSignal = ""
        var onbuild: [String] = []  // this image's triggers
        var triggers: [String] = []  // the base's, run right after FROM and not passed on
        var key = ""  // cache key of the last step
        var snap = ""  // cache key of the last step that made the root (FROM, RUN, COPY, ADD): its snapshot
        var chain: String?  // the parent of the next layer, nil until the first commit
        var lower = ""  // the table under root, including chains/empty
        var diffs: [String] = []  // its layers' diff IDs, the base's first
    }

    static func architecture(_ platform: String) throws -> String {
        let fields = platform.lowercased().split(separator: "/", omittingEmptySubsequences: false)
        guard (2...3).contains(fields.count), !fields.contains(""), let arch = Registry.arch(platform: platform) else {
            throw Failure("unsupported build platform \(platform)")
        }
        return arch
    }

    final class Builder {
        typealias Stage = Build.Stage
        var progress: ((String) -> BuildStep)?
        var targetArch = "arm64"
        var spawn: ([String], [String], String) throws -> Int32 = { try Run.spawnSelf($0, env: $1, in: $2) }
        var stages: [Stage] = []
        var ignore: [Pattern] = [], ignoreHasExceptions = false
        var secretProvider: ((String) throws -> Data?)?
        var downloads: [String: (path: String, digest: String)] = [:]  // ADD's URLs, fetched once a build
        var buildSession: BuildStream?
        var sources = BuildSources()
        var checkedImages: [String: String] = [:]
        var links: [String: BuildEvaluation] = [:]
        var externalCache: ExternalCache?
        var exportCache = false
        var ctx = ""
        var sourceRoot: ((LLBMessage) throws -> String)?
        let pin = "build-" + UUID().uuidString
        var dir = ""
        var sdir = ""  // (the stages' roots: under store.noindex, which Spotlight leaves alone)
        var serial = 0  // names for the build's scratch files

        func beginSolve() {
            dir = "\(Store.home)/b/\(pin)"
            sdir = "\(Store.home)/store.noindex/b/\(pin)"
            Store.mkdirs(dir)
            Store.mkdirs(sdir)
        }

        func endSolve() {
            for st in stages { Store.destroyShared(st.root) }
            Store.rmrf(sdir)
            Store.rmrf(dir)
            Store.unpin(pin)
        }

        // ---- helpers
        static func keyNext(_ key: inout String, _ step: String) {  // key = sha256(key + "\n" + step)
            key = Store.sha256(Data((key + "\n" + step).utf8))
        }

    }
}
