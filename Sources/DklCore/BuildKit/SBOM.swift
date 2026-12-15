import Darwin
import Foundation

// Run the scanner as a guest with only the final filesystem mounted read-only.
// Its bundle supplies predicates. The exporter binds them to the actual
// per-platform manifest, which does not exist yet at scan time.
struct SBOMScanner {
    let generator: String
    let parameters: [String: String]

    init(_ options: String) throws {
        var image = "docker/buildkit-syft-scanner:stable-1"
        var parameters = [String: String]()
        for item in options.split(separator: ",") {
            let pair = item.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
            guard pair.count == 2 else { throw Failure("invalid SBOM option") }
            let key = pair[0].uppercased()
            if key == "GENERATOR" {
                image = String(pair[1])
            } else {
                guard !key.isEmpty, !["SOURCE", "SOURCE_EXTRAS", "DESTINATION"].contains(key),
                    key.utf8.allSatisfy({ (65...90).contains($0) || (48...57).contains($0) || $0 == 95 })
                else { throw Failure("unsupported SBOM option") }
                parameters[key] = String(pair[1])
            }
        }
        guard !image.isEmpty, image != "scratch", !image.contains("://") else { throw Failure("invalid SBOM generator") }
        generator = image
        self.parameters = parameters
    }

    func scan(_ image: String, sources: BuildSources, policy: SourcePolicy?, step: BuildStep) throws -> [[String: Any]] {
        let builder = Build.Builder()
        builder.beginSolve()
        defer { builder.endSolve() }
        let checked = try policy?.checkImage(generator, arch: "arm64")
        var scanner = try builder.fromStage(checked ?? generator, name: nil, arch: "arm64", snapshot: checked != nil)
        let args = (scanner.entry ?? []) + (scanner.cmd ?? [])
        guard !args.isEmpty else { throw Failure("SBOM generator has no command") }
        let root = try sources.snapshot(image)
        let output = builder.scratch("sbom")
        let tmp = builder.scratch("tmp")
        for dir in [output, tmp] {
            try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: false)
        }
        scanner.env["BUILDKIT_SCAN_SOURCE"] = "/run/src/core/sbom"
        scanner.env["BUILDKIT_SCAN_DESTINATION"] = "/run/out/"
        for (key, value) in parameters { scanner.env["BUILDKIT_SCAN_" + key] = value }
        builder.stages.append(scanner)
        try builder.run(scanner, args, volumes: [root + ":/run/src/core/sbom:ro", output + ":/run/out", tmp + ":/tmp"], step: step)
        let files = try FileManager.default.contentsOfDirectory(atPath: output).sorted()
        guard !files.isEmpty, files.count <= 64 else { throw Failure("invalid SBOM bundle size") }
        var remaining = 64 << 20
        return try files.map { file in
            let fd = open(output + "/" + file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
            guard fd >= 0 else { throw Failure("cannot read SBOM output") }
            let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
            defer { try? handle.close() }
            var st = stat()
            guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG, st.st_size > 0, st.st_size <= remaining,
                let bytes = try handle.read(upToCount: Int(st.st_size)), bytes.count == st.st_size,
                let statement = try JSONSerialization.jsonObject(with: bytes) as? [String: Any],
                statement["predicateType"] as? String == "https://spdx.dev/Document",
                let predicate = statement["predicate"] as? [String: Any], predicate["spdxVersion"] is String
            else { throw Failure("expected an in-toto SPDX document from SBOM generator") }
            remaining -= bytes.count
            return predicate
        }
    }
}
