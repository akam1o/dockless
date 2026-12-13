import Darwin
import Foundation

extension API {
    // Moby DeviceRequest.Capabilities is a list of alternatives, each a list of capabilities.
    // All driver names and device selections use the same virtual render node.
    static func gpuDirectory(_ hc: [String: Any]) throws -> String? {
        let request = (hc["DeviceRequests"] as? [[String: Any]])?.first { r in
            let count = r["Count"] as? Int ?? 0
            let selected = count == -1 || count > 0 || (r["DeviceIDs"] as? [String])?.isEmpty == false
            return selected && (r["Capabilities"] as? [[String]])?.contains { $0.contains("gpu") } == true
        }
        let device = (hc["Devices"] as? [[String: Any]])?.compactMap { $0["PathOnHost"] as? String }.first {
            $0 == "/dev/dri" || $0 == "/dev/dri/renderD128"
        }
        guard request != nil || device != nil else { return nil }
        let override = ProcessInfo.processInfo.environment["DOCKLESS_GPU"] ?? ""
        let dir = override.isEmpty ? (Run.selfPath as NSString).deletingLastPathComponent : URL(fileURLWithPath: override).path
        for lib in ["libgfxstream_backend.dylib", "libvulkan_kosmickrisp.dylib"] {
            let path = "\(dir)/\(lib)"
            var info = stat()
            if stat(path, &info) == 0, info.st_mode & S_IFMT == S_IFREG, access(path, R_OK) == 0 { continue }
            if let request {
                let driver = request["Driver"] as? String ?? ""
                throw APIError(500, "could not select device driver \"\(driver)\" with capabilities: [[gpu]]")
            }
            throw APIError(500, "error gathering device information while adding custom device \"\(device!)\": no such file or directory")
        }
        return dir
    }
}
