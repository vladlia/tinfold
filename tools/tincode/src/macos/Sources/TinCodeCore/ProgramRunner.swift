import Foundation

/// Persisted per-workspace run configuration (stored in Application Support, never auto-executed on restore).
public struct RunConfiguration: Codable, Hashable, Sendable {
    public var projectRoot: String
    /// Optional entry file (e.g. a `.tin` file) run via the detected compiler.
    public var entryFile: String?
    /// Optional explicit executable + arguments (takes precedence over `entryFile`).
    public var command: [String]?
    public var arguments: [String]
    public var workingDirectory: String

    public init(
        projectRoot: String,
        entryFile: String? = nil,
        command: [String]? = nil,
        arguments: [String] = [],
        workingDirectory: String? = nil
    ) {
        self.projectRoot = projectRoot
        self.entryFile = entryFile
        self.command = command
        self.arguments = arguments
        self.workingDirectory = workingDirectory ?? projectRoot
    }
}

/// A resolved executable command ready to run in a project.
public struct RunTarget: Hashable, Sendable {
    public let program: String
    public let arguments: [String]
    public let workingDirectory: String
    public let projectRoot: String
    public let ecosystem: Ecosystem?
    public let title: String

    public init(
        program: String, arguments: [String], workingDirectory: String,
        projectRoot: String, ecosystem: Ecosystem? = nil, title: String
    ) {
        self.program = program
        self.arguments = arguments
        self.workingDirectory = workingDirectory
        self.projectRoot = projectRoot
        self.ecosystem = ecosystem
        self.title = title
    }

    /// Launch identity for independent Run trust prompts.
    public var launch: Launch {
        Launch(program: program, arguments: arguments, options: workingDirectory)
    }

    public var commandLine: String {
        ([program] + arguments).joined(separator: " ")
    }
}

/// Runs a workspace program in its own process group, streaming bounded UTF-8 output to the UI.
@MainActor @Observable public final class ProgramRunner {
    public enum State: Equatable, Sendable {
        case idle
        case running
        case exited(Int32)
        case failed(String)
    }

    public static let maxOutputBytes = 256 * 1024

    public private(set) var state = State.idle
    public private(set) var output = ""
    public private(set) var currentTarget: RunTarget?
    public var isRunning: Bool { state == .running }

    @ObservationIgnored private var runID = UUID()
    @ObservationIgnored private var process: Process?
    @ObservationIgnored private var processGroupID: pid_t?
    @ObservationIgnored private var stopTask: Task<Void, Never>?

    public init() {}

    public func clear() {
        output = ""
        if !isRunning { state = .idle }
    }

    /// Starts `target` if idle. Prevents overlapping launches.
    public func start(_ target: RunTarget, folders: [String]) {
        guard !isRunning else { return }
        let id = UUID()
        runID = id
        currentTarget = target
        output = ""
        state = .running

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: target.program)
        proc.arguments = target.arguments
        proc.currentDirectoryURL = URL(fileURLWithPath: target.workingDirectory)
        var env = ProcessInfo.processInfo.environment
        if !folders.isEmpty { env["PATH"] = folders.joined(separator: ":") }
        proc.environment = env

        let pipe = Pipe()
        proc.standardOutput = pipe
        proc.standardError = pipe
        proc.standardInput = FileHandle.nullDevice

        do {
            try proc.run()
            // Isolate into its own process group so stopping terminates child descendants too.
            _ = setpgid(proc.processIdentifier, proc.processIdentifier)
            processGroupID = proc.processIdentifier
        } catch {
            state = .failed(error.localizedDescription)
            return
        }
        process = proc

        let reader = pipe.fileHandleForReading
        Task.detached { [weak self] in
            var pending = Data()
            var batch = ""
            // Flush the first chunk immediately so sparse startup output appears without delay.
            var lastFlush = ContinuousClock.now - .milliseconds(50)
            while true {
                let chunk = reader.availableData
                if chunk.isEmpty { break }
                pending.append(chunk)
                if let text = Self.decodeCompleteUTF8(&pending), !text.isEmpty {
                    batch.append(text)
                    let now = ContinuousClock.now
                    if batch.utf8.count >= 16_384 || now - lastFlush >= .milliseconds(25) {
                        let out = batch
                        batch = ""
                        lastFlush = now
                        await self?.append(out, for: id)
                    }
                }
            }
            if !pending.isEmpty {
                batch.append(String(decoding: pending, as: UTF8.self))
            }
            if !batch.isEmpty {
                await self?.append(batch, for: id)
            }
        }

        proc.terminationHandler = { [weak self] finished in
            let code = finished.terminationStatus
            Task { @MainActor [weak self] in
                self?.finish(code: code, for: id)
            }
        }
    }

    /// Terminates the running process group cleanly (SIGTERM, then SIGKILL after 2 seconds).
    public func stop() {
        guard let pid = processGroupID ?? process?.processIdentifier else {
            if isRunning { state = .failed("Stopped.") }
            return
        }
        _ = kill(-pid, SIGTERM)
        if kill(pid, 0) == 0 { _ = kill(pid, SIGTERM) }
        // Keep escalation bound to this specific process group even if another run starts.
        stopTask = Task.detached {
            do { try await Task.sleep(for: .seconds(2)) } catch { return }
            if kill(-pid, 0) == 0 { _ = kill(-pid, SIGKILL) }
            if kill(pid, 0) == 0 { _ = kill(pid, SIGKILL) }
        }
    }

    private func append(_ text: String, for id: UUID) {
        guard id == runID else { return }
        output.append(text)
        let marker = "…(output truncated)\n"
        if output.utf8.count > Self.maxOutputBytes {
            let budget = max(0, Self.maxOutputBytes - marker.utf8.count)
            let excess = output.utf8.count - budget
            var cut = output.utf8.index(output.utf8.startIndex, offsetBy: excess, limitedBy: output.utf8.endIndex)
                ?? output.utf8.endIndex
            while cut < output.utf8.endIndex && cut.samePosition(in: output) == nil {
                cut = output.utf8.index(after: cut)
            }
            let aligned = cut.samePosition(in: output) ?? output.endIndex
            output = marker + output[aligned...]
        }
    }

    private func finish(code: Int32, for id: UUID) {
        guard id == runID else { return }
        process = nil
        if let pid = processGroupID, kill(-pid, 0) != 0 {
            stopTask?.cancel()
            stopTask = nil
            processGroupID = nil
        }
        state = .exited(code)
    }

    /// Decodes complete UTF-8 scalar sequences, preserving trailing incomplete bytes for the next chunk.
    nonisolated static func decodeCompleteUTF8(_ data: inout Data) -> String? {
        guard !data.isEmpty else { return nil }
        var validCount = data.count
        let inspect = min(data.count, 4)
        for back in 1...inspect {
            let idx = data.index(data.endIndex, offsetBy: -back)
            let byte = data[idx]
            if byte < 0x80 { break }
            if byte >= 0xC0 {
                let needed = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : 2
                if back < needed { validCount = data.count - back }
                break
            }
        }
        guard validCount > 0 else { return nil }
        let slice = data.prefix(validCount)
        data.removeFirst(validCount)
        return String(decoding: slice, as: UTF8.self)
    }
}
