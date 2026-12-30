import Foundation

/// App-wide Git coordinator:
/// - Serializes mutations per `repositoryID` via an explicit async FIFO queue (preventing Swift actor reentrancy races).
/// - Enforces a global read concurrency cap (max 4 concurrent `git` read processes).
/// - Owns the 16 MiB byte-bounded LRU base-blob cache.
public actor GitCoordinator {
    public static let maxConcurrentReads = 4
    public static let maxBlobCacheBytes = 16 * 1024 * 1024

    public enum Availability: Sendable, Equatable {
        case unknown
        case available(executable: String, version: String)
        case unavailable(String)
    }

    private var availability: Availability = .unknown
    private var mutationTails: [String: Task<Void, Never>] = [:]
    private var activeReads = 0
    private var readWaiters: [CheckedContinuation<Void, Never>] = []

    // Byte-bounded 16 MiB LRU cache keyed by "\(repoID)|\(spec)" -> Data
    private struct CacheEntry {
        let key: String
        let data: Data
        var stamp: UInt64
    }
    private var blobCache: [String: CacheEntry] = [:]
    private var cacheBytes = 0
    private var cacheClock: UInt64 = 0

    public init() {}

    /// Resolves and checks `git` >= 2.36 once per app lifetime.
    public func ensureGit(pathFolders: [String]) async -> Availability {
        if availability != .unknown { return availability }
        guard let exe = GitRunner.resolveExecutable(pathFolders: pathFolders) else {
            availability = .unavailable("Git was not found on PATH or /usr/bin/git.")
            return availability
        }
        do {
            let res = try await GitRunner.run(executable: exe, arguments: ["--version"], readOnly: true)
            guard res.succeeded, let ver = GitRunner.parseVersion(res.stdoutString) else {
                availability = .unavailable("Could not determine Git version.")
                return availability
            }
            if !GitRunner.isSupportedVersion(ver) {
                availability = .unavailable("Git \(ver.major).\(ver.minor) is too old; TinCode requires Git 2.36 or newer.")
                return availability
            }
            availability = .available(executable: exe, version: "\(ver.major).\(ver.minor)")
        } catch {
            availability = .unavailable("Git check failed: \(error.localizedDescription)")
        }
        return availability
    }

    public func executable(pathFolders: [String]) async throws -> String {
        switch await ensureGit(pathFolders: pathFolders) {
        case .available(let exe, _): return exe
        case .unavailable(let reason): throw GitError.notAvailable(reason)
        case .unknown: throw GitError.notAvailable("Git is unavailable.")
        }
    }

    /// Runs a read-only Git operation under the global 4-process concurrency limit.
    public func runRead<T: Sendable>(_ work: @Sendable () async throws -> T) async throws -> T {
        await acquireReadSlot()
        defer { releaseReadSlot() }
        return try await work()
    }

    /// Serializes a mutation for `repositoryID` in strict FIFO order, never cancelling an in-flight mutation.
    public func enqueueMutation<T: Sendable>(
        for repositoryID: String,
        _ work: @escaping @Sendable () async throws -> T
    ) async throws -> T {
        let previous = mutationTails[repositoryID]
        let box = ResultBox<T>()
        let task = Task<Void, Never> {
            await previous?.value
            do {
                box.set(.success(try await work()))
            } catch {
                box.set(.failure(error))
            }
        }
        mutationTails[repositoryID] = task
        await task.value
        return try box.take()
    }

    // MARK: - Byte-bounded LRU Blob Cache (16 MiB cap)

    public func cachedBlob(repositoryID: String, spec: String) -> Data? {
        let key = "\(repositoryID)|\(spec)"
        guard var entry = blobCache[key] else { return nil }
        cacheClock += 1
        entry.stamp = cacheClock
        blobCache[key] = entry
        return entry.data
    }

    public func storeBlob(_ data: Data, repositoryID: String, spec: String) {
        guard data.count <= Self.maxBlobCacheBytes else { return }
        let key = "\(repositoryID)|\(spec)"
        if let old = blobCache.removeValue(forKey: key) {
            cacheBytes -= old.data.count
        }
        cacheClock += 1
        blobCache[key] = CacheEntry(key: key, data: data, stamp: cacheClock)
        cacheBytes += data.count
        while cacheBytes > Self.maxBlobCacheBytes {
            guard let oldest = blobCache.values.min(by: { $0.stamp < $1.stamp }) else { break }
            blobCache.removeValue(forKey: oldest.key)
            cacheBytes -= oldest.data.count
        }
    }

    public func invalidateBlobs(for repositoryID: String) {
        let prefix = "\(repositoryID)|"
        for (key, entry) in blobCache where key.hasPrefix(prefix) {
            blobCache.removeValue(forKey: key)
            cacheBytes -= entry.data.count
        }
    }

    public var currentCacheBytes: Int { cacheBytes }

    private func acquireReadSlot() async {
        if activeReads < Self.maxConcurrentReads {
            activeReads += 1
            return
        }
        await withCheckedContinuation { cont in
            readWaiters.append(cont)
        }
    }

    private func releaseReadSlot() {
        if !readWaiters.isEmpty {
            let next = readWaiters.removeFirst()
            next.resume()
        } else {
            activeReads = max(0, activeReads - 1)
        }
    }
}

private final class ResultBox<T: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var result: Result<T, Error>?

    func set(_ r: Result<T, Error>) { lock.withLock { result = r } }
    func take() throws -> T {
        try lock.withLock {
            guard let result else { throw GitError.commandFailed("Mutation did not produce a result.") }
            return try result.get()
        }
    }
}
