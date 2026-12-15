import Foundation

// Linked Bake targets share a single evaluation of the producer.
final class BuildEvaluation: @unchecked Sendable {
    private let lock = NSLock()
    private var result: Result<String, Error>?
    private var work: (() throws -> String)?
    init(_ work: @escaping () throws -> String) { self.work = work }
    func value() throws -> String {
        try lock.withLock {
            if let work {
                result = Result { try work() }
                self.work = nil
            }
            return try result!.get()
        }
    }
}
