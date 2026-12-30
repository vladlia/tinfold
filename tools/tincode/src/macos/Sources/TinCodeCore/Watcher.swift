import CoreServices
import Foundation

/// Reports changes in folders and everything in them.
@MainActor final class Watcher {
    /// Gets the changed paths, or nil if macOS lost track of them.
    private let onChange: ([String]?) -> Void
    nonisolated(unsafe) private var stream: FSEventStreamRef?

    init?(_ folders: [String], onChange: @escaping ([String]?) -> Void) {
        self.onChange = onChange
        guard !folders.isEmpty else { return nil }
        var context = FSEventStreamContext(
            version: 0, info: Unmanaged.passUnretained(self).toOpaque(), retain: nil, release: nil,
            copyDescription: nil)
        let report: FSEventStreamCallback = { _, info, count, paths, flags, _ in
            guard let info else { return }
            let lost = UInt32(
                kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagRootChanged)
            let isComplete = (0..<count).allSatisfy { flags[$0] & lost == 0 }
            let changed = Unmanaged<CFArray>.fromOpaque(paths).takeUnretainedValue() as? [String]
            // The stream runs on the main queue.
            MainActor.assumeIsolated {
                Unmanaged<Watcher>.fromOpaque(info).takeUnretainedValue().onChange(isComplete ? changed : nil)
            }
        }
        stream = FSEventStreamCreate(
            nil, report, &context, folders as CFArray, FSEventStreamEventId(kFSEventStreamEventIdSinceNow), 0.1,
            FSEventStreamCreateFlags(
                kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagUseCFTypes
                    | kFSEventStreamCreateFlagWatchRoot | kFSEventStreamCreateFlagNoDefer))
        guard let stream else { return nil }
        FSEventStreamSetDispatchQueue(stream, .main)
        FSEventStreamStart(stream)
    }

    deinit {
        guard let stream else { return }
        FSEventStreamStop(stream)
        FSEventStreamInvalidate(stream)
        FSEventStreamRelease(stream)
    }
}
