import Foundation
import SwiftProtobuf
import Synchronization

// Distribution v2 monolithic uploads. Only the final manifest PUT publishes
// the tag. Delegate registry challenges to the requesting Buildx session.
final class RegistryPush: NSObject, URLSessionTaskDelegate, @unchecked Sendable {
    private let base: URL
    private let tag: String
    private let reference: Store.Ref

    init(_ name: String) throws {
        let ref = Store.Ref(name)
        if ProcessInfo.processInfo.environment["DOCKLESS_TEST_LOCAL_PUSH"] == "1" && !ref.loopback {
            throw Failure("test registry must be on loopback")
        }
        let scheme = ref.loopback ? "http" : "https"
        guard !name.contains("@"), ref.repo.range(of: #"^[a-z0-9]+([._/-]+[a-z0-9]+)*$"#, options: .regularExpression) != nil,
            ref.tag.range(of: #"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$"#, options: .regularExpression) != nil,
            let url = URL(string: scheme + "://" + ref.registry + "/v2/" + ref.repo + "/"),
            url.host != nil, url.user == nil, url.password == nil, url.query == nil, url.fragment == nil,
            url.path == "/v2/" + ref.repo
        else { throw Failure("invalid registry push reference") }
        base = url
        tag = ref.tag
        reference = ref
    }

    func urlSession(
        _ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest, completionHandler: @escaping @Sendable (URLRequest?) -> Void
    ) {
        completionHandler(nil)
    }

    func authorization(_ challenge: String, session: BuildStream, pullOnly: Bool = false) throws -> String {
        let host = reference.registry
        let service = "/moby.filesync.v1.Auth/"
        if challenge.lowercased().hasPrefix("basic ") {
            let request = Bk_CredentialsRequest.with { $0.host = host }
            guard let data = try SessionCall.request(session, path: service + "Credentials", message: request) else {
                throw Failure("registry credentials unavailable")
            }
            let credentials = try Bk_CredentialsResponse(serializedBytes: data)
            guard !credentials.username.isEmpty, !credentials.username.contains(":"), !credentials.secret.isEmpty else {
                throw Failure("registry login required")
            }
            return "Basic " + Data((credentials.username + ":" + credentials.secret).utf8).base64EncodedString()
        }
        guard challenge.lowercased().hasPrefix("bearer "), let fields = Registry.bearerFields(challenge),
            let realm = fields["realm"], let url = URL(string: realm), url.user == nil, url.password == nil,
            (url.scheme == base.scheme && url.host == base.host && url.port == base.port)
                || (host == "registry-1.docker.io" && url.scheme == "https" && url.host == "auth.docker.io" && url.port == nil)
        else { throw Failure("unsupported registry authentication realm") }
        let request = Bk_FetchTokenRequest.with {
            $0.host = host
            $0.clientID = "dockless"
            $0.realm = realm
            $0.service = fields["service"] ?? ""
            $0.scopes = ["repository:" + reference.repo + (pullOnly ? ":pull" : ":pull,push")]
        }
        guard let data = try SessionCall.request(session, path: service + "FetchToken", message: request) else {
            throw Failure("registry token unavailable")
        }
        let token = try Bk_FetchTokenResponse(serializedBytes: data).token
        guard !token.isEmpty, token.utf8.count <= 16384, token.utf8.allSatisfy({ (33...126).contains($0) }) else {
            throw Failure("invalid registry token response")
        }
        return "Bearer " + token
    }

    func push(_ image: OCIOutput, using mux: BuildStream) throws {
        var auth: String?
        let config = URLSessionConfiguration.ephemeral
        config.httpCookieStorage = nil
        config.urlCredentialStorage = nil
        config.timeoutIntervalForResource = 600
        let session = URLSession(configuration: config, delegate: self, delegateQueue: nil)
        defer { session.invalidateAndCancel() }

        @discardableResult
        func call(_ method: String, _ url: URL, _ blob: OCIOutput.Blob? = nil, expect: Int, retry: Bool = true) throws -> HTTPURLResponse {
            guard url.scheme == base.scheme, url.host == base.host, url.port == base.port, url.user == nil, url.password == nil else {
                throw Failure("registry returned an upload URL outside its origin")
            }
            var req = URLRequest(url: url)
            req.httpMethod = method
            if let auth { req.setValue(auth, forHTTPHeaderField: "Authorization") }
            req.setValue(blob?.type ?? "application/octet-stream", forHTTPHeaderField: "Content-Type")
            let done = DispatchSemaphore(value: 0)
            let response = Mutex<HTTPURLResponse?>(nil)
            let complete: @Sendable (Data?, URLResponse?, Error?) -> Void = { _, reply, error in
                if error == nil { response.withLock { $0 = reply as? HTTPURLResponse } }
                done.signal()
            }
            let task: URLSessionTask
            if let blob {
                task = session.uploadTask(with: req, fromFile: blob.file, completionHandler: complete)
            } else {
                task = session.dataTask(with: req, completionHandler: complete)
            }
            task.resume()
            done.wait()
            guard let result = response.withLock({ $0 }) else { throw Failure("registry upload failed") }
            if retry, result.statusCode == 401, let challenge = result.value(forHTTPHeaderField: "WWW-Authenticate") {
                auth = try authorization(challenge, session: mux)
                return try call(method, url, blob, expect: expect, retry: false)
            }
            guard result.statusCode == expect else { throw Failure("registry push: HTTP " + String(result.statusCode)) }
            return result
        }

        for blob in image.blobs.values where ![OCIOutput.manifestType, OCIOutput.indexType].contains(blob.type) {
            let start = base.appendingPathComponent("blobs/uploads", isDirectory: true)
            let response = try call("POST", start, expect: 202)
            guard let location = response.value(forHTTPHeaderField: "Location"), let url = URL(string: location, relativeTo: start)?.absoluteURL,
                var components = URLComponents(url: url, resolvingAgainstBaseURL: false)
            else { throw Failure("missing registry upload location") }
            let prior = components.percentEncodedQuery
            components.percentEncodedQuery = (prior.map { $0 + "&" } ?? "") + "digest=" + blob.digest
            guard let destination = components.url else { throw Failure("invalid registry upload location") }
            let body = OCIOutput.Blob(file: blob.file, size: blob.size, digest: blob.digest, type: "application/octet-stream")
            try call("PUT", destination, body, expect: 201)
        }
        let manifests = base.appendingPathComponent("manifests", isDirectory: true)
        if image.root.type == OCIOutput.indexType {
            for manifest in image.manifests {
                try call("PUT", manifests.appendingPathComponent(manifest.digest), manifest, expect: 201)
            }
        }
        try call("PUT", manifests.appendingPathComponent(tag), image.root, expect: 201)
    }
}
