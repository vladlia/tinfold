@preconcurrency import Dispatch
import Foundation

/// Result of running a `git` subprocess.
public struct GitProcessResult: Sendable {
    public let status: Int32
    public let stdout: Data
    public let stderr: Data
    public let stdoutTruncated: Bool

    public var stdoutString: String { String(decoding: stdout, as: UTF8.self) }
    public var stderrString: String { String(decoding: stderr, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines) }
    public var succeeded: Bool { status == 0 }
}

/// Pure nonisolated async `git` process runner with sanitized environment, bounded output, and timeout.
public enum GitRunner {
    public static let minVersion = (major: 2, minor: 36)
    public static let maxOutputBytes = 16 * 1024 * 1024
    public static let defaultReadTimeout: Duration = .seconds(15)

    private static let strippedEnvKeys: Set<String> = [
        "GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
        "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG_PARAMETERS",
    ]

    public static let readOnlyFlags = [
        "--literal-pathspecs",
        "-c", "core.fsmonitor=false",
        "-c", "core.hooksPath=/dev/null",
        "-c", "core.quotepath=false",
        "-c", "color.ui=false",
        "-c", "diff.noprefix=false",
    ]

    public static let mutationFlags = ["--literal-pathspecs"]

    /// Resolves `git` strictly from system/user `$PATH` or `/usr/bin/git` — never workspace-local paths.
    public static func resolveExecutable(pathFolders: [String]) -> String? {
        let fm = FileManager.default
        for folder in pathFolders {
            let candidate = Paths.join(folder, "git")
            if fm.isExecutableFile(atPath: candidate) { return candidate }
        }
        if fm.isExecutableFile(atPath: "/usr/bin/git") { return "/usr/bin/git" }
        return nil
    }

    /// Parses `git version X.Y.Z...` and checks `>= 2.36`.
    public static func parseVersion(_ output: String) -> (major: Int, minor: Int)? {
        guard let range = output.range(of: #"\d+\.\d+"#, options: .regularExpression) else { return nil }
        let parts = output[range].split(separator: ".")
        guard parts.count >= 2, let major = Int(parts[0]), let minor = Int(parts[1]) else { return nil }
        return (major, minor)
    }

    public static func isSupportedVersion(_ version: (major: Int, minor: Int)) -> Bool {
        version.major > minVersion.major || (version.major == minVersion.major && version.minor >= minVersion.minor)
    }

    public static func sanitizedEnvironment(readOnly: Bool) -> [String: String] {
        var env = ProcessInfo.processInfo.environment
        for key in strippedEnvKeys { env.removeValue(forKey: key) }
        env["GIT_TERMINAL_PROMPT"] = "0"
        env["LC_ALL"] = "C"
        if readOnly { env["GIT_OPTIONAL_LOCKS"] = "0" }
        return env
    }

    /// Detects Git's `safe.directory` dubious ownership rejection.
    public static func isOwnershipError(_ stderr: String) -> Bool {
        stderr.localizedCaseInsensitiveContains("dubious ownership")
            || stderr.localizedCaseInsensitiveContains("safe.directory")
    }

    /// Runs `git` off the main thread, draining stdout and stderr concurrently with optional stdin and timeout.
    public static func run(
        executable: String,
        arguments: [String],
        cwd: String? = nil,
        readOnly: Bool,
        stdinData: Data? = nil,
        timeout: Duration? = defaultReadTimeout,
        maxBytes: Int = maxOutputBytes
    ) async throws -> GitProcessResult {
        try Task.checkCancellation()
        return try await withCheckedThrowingContinuation { continuation in
            let process = Process()
            process.executableURL = URL(fileURLWithPath: executable)
            process.arguments = arguments
            process.environment = sanitizedEnvironment(readOnly: readOnly)
            if let cwd { process.currentDirectoryURL = URL(fileURLWithPath: cwd) }

            let stdoutPipe = Pipe()
            let stderrPipe = Pipe()
            process.standardOutput = stdoutPipe
            process.standardError = stderrPipe

            var stdinPipe: Pipe?
            if stdinData != nil {
                let pipe = Pipe()
                process.standardInput = pipe
                stdinPipe = pipe
            }

            let state = RunState()
            let group = DispatchGroup()
            let queue = DispatchQueue(label: "tincode.git.runner", attributes: .concurrent)

            func drain(_ handle: FileHandle, into store: @escaping @Sendable (Data, Bool) -> Void) {
                group.enter()
                queue.async {
                    var data = Data()
                    var truncated = false
                    while true {
                        let chunk = handle.availableData
                        if chunk.isEmpty { break }
                        if data.count < maxBytes {
                            let remain = maxBytes - data.count
                            if chunk.count > remain { truncated = true }
                            data.append(chunk.prefix(remain))
                        } else {
                            truncated = true
                        }
                    }
                    store(data, truncated)
                    group.leave()
                }
            }

            do {
                try process.run()
            } catch {
                continuation.resume(throwing: GitError.notAvailable(error.localizedDescription))
                return
            }

            if let stdinData, let pipe = stdinPipe {
                queue.async {
                    pipe.fileHandleForWriting.write(stdinData)
                    try? pipe.fileHandleForWriting.close()
                }
            }

            drain(stdoutPipe.fileHandleForReading) { state.setStdout($0, truncated: $1) }
            drain(stderrPipe.fileHandleForReading) { d, _ in state.setStderr(d) }

            let timeoutWork: DispatchWorkItem?
            if let timeout {
                let seconds = Double(timeout.components.seconds) + Double(timeout.components.attoseconds) / 1e18
                let item = DispatchWorkItem {
                    if process.isRunning {
                        state.markTimedOut()
                        process.terminate()
                    }
                }
                queue.asyncAfter(deadline: .now() + seconds, execute: item)
                timeoutWork = item
            } else {
                timeoutWork = nil
            }

            process.terminationHandler = { proc in
                timeoutWork?.cancel()
                group.notify(queue: queue) {
                    if state.timedOut {
                        continuation.resume(throwing: GitError.commandFailed("Git command timed out."))
                    } else {
                        continuation.resume(returning: GitProcessResult(
                            status: proc.terminationStatus,
                            stdout: state.stdout,
                            stderr: state.stderr,
                            stdoutTruncated: state.stdoutTruncated))
                    }
                }
            }
        }
    }
}

private final class RunState: @unchecked Sendable {
    private let lock = NSLock()
    private var _stdout = Data()
    private var _stderr = Data()
    private var _stdoutTruncated = false
    private var _timedOut = false

    func setStdout(_ d: Data, truncated: Bool) {
        lock.withLock {
            _stdout = d
            _stdoutTruncated = truncated
        }
    }
    func setStderr(_ d: Data) { lock.withLock { _stderr = d } }
    func markTimedOut() { lock.withLock { _timedOut = true } }
    var stdout: Data { lock.withLock { _stdout } }
    var stderr: Data { lock.withLock { _stderr } }
    var stdoutTruncated: Bool { lock.withLock { _stdoutTruncated } }
    var timedOut: Bool { lock.withLock { _timedOut } }
}
