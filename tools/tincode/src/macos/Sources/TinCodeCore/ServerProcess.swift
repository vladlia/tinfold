import Foundation

/// A JSON value on its way between threads. Nobody changes it.
struct Message: @unchecked Sendable {
    let body: [String: Any]
}

/// Cuts the output of a server into messages.
struct MessageReader {
    private var data = Data()

    /// Fails if the output doesn't follow the protocol.
    mutating func read(_ new: Data) throws -> [Message] {
        data.append(new)
        var messages: [Message] = []
        var start = data.startIndex
        // One move of the rest for all messages.
        defer { if !messages.isEmpty { data = Data(data[start...]) } }
        while let end = data.range(of: Data("\r\n\r\n".utf8), in: start..<data.endIndex) {
            guard let length = Self.length(data[start..<end.lowerBound]) else { throw Self.problem }
            guard data.endIndex - end.upperBound >= length else { return messages }
            let body = data[end.upperBound..<end.upperBound + length]
            guard let json = try? JSONSerialization.jsonObject(with: body) as? [String: Any] else { throw Self.problem }
            messages.append(Message(body: json))
            start = end.upperBound + length
        }
        // A program that isn't a server can print without an end.
        if data.count > 1 << 16, data.range(of: Data("Content-Length".utf8)) == nil { throw Self.problem }
        return messages
    }

    private static let problem = Problem("The program doesn't answer like a language server.")

    private static func length(_ header: Data) -> Int? {
        for line in String(decoding: header, as: UTF8.self).components(separatedBy: "\r\n") {
            let parts = line.split(separator: ":", maxSplits: 1)
            if parts.count == 2, parts[0].lowercased() == "content-length" {
                return Int(parts[1].trimmingCharacters(in: .whitespaces)).flatMap { $0 >= 0 ? $0 : nil }
            }
        }
        return nil
    }
}

/// A running server. All its events come in order on the main actor.
@MainActor final class ServerProcess {
    enum Event {
        case message([String: Any])
        case log(String)
        /// The last one, with the reason if the process ended by itself or failed.
        case ended(String)
    }

    private let process = Process()
    private let input = Pipe()
    /// A server that doesn't read must not stop the app, so a queue of its own writes.
    private let writer = DispatchQueue(label: "tincode.server")
    private let writeLimit: TimeInterval

    /// Starts the program in `root`. It ends if it doesn't read a message within `writeLimit`.
    init(
        _ launch: Launch, in root: String, _ folders: [String], writeLimit: TimeInterval,
        onEvent: @escaping @MainActor (Event) -> Void
    ) throws {
        self.writeLimit = writeLimit
        let output = Pipe(), errors = Pipe()
        process.executableURL = URL(fileURLWithPath: launch.program)
        process.arguments = launch.arguments
        process.currentDirectoryURL = URL(fileURLWithPath: root)
        process.environment = ProcessInfo.processInfo.environment.merging(
            ["PATH": folders.joined(separator: ":")]) { $1 }
        process.standardInput = input
        process.standardOutput = output
        process.standardError = errors
        // Writing to a server that has ended is an error, not a signal that ends the app.
        _ = fcntl(input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1)
        // The main queue keeps the order, which separate tasks wouldn't.
        let send = { @Sendable (event: @escaping @Sendable () -> Event) in
            DispatchQueue.main.async { MainActor.assumeIsolated { onEvent(event()) } }
        }
        nonisolated(unsafe) var reader = MessageReader()
        let process = process
        output.fileHandleForReading.readabilityHandler = { handle in
            let data = handle.availableData
            guard !data.isEmpty else { return handle.readabilityHandler = nil }
            do {
                for message in try reader.read(data) { send { .message(message.body) } }
            } catch {
                handle.readabilityHandler = nil
                let text = error.localizedDescription
                send { .log(text + "\n") }
                kill(process.processIdentifier, SIGKILL)
            }
        }
        errors.fileHandleForReading.readabilityHandler = { handle in
            let data = handle.availableData
            guard !data.isEmpty else { return handle.readabilityHandler = nil }
            send { .log(String(decoding: data, as: UTF8.self)) }
        }
        process.terminationHandler = { process in
            let reason = process.terminationReason == .exit ? "with code" : "by signal"
            let text = "The server ended \(reason) \(process.terminationStatus)."
            send { .ended(text) }
        }
        try process.run()
    }

    func send(_ body: [String: Any]) {
        let message = Message(body: body), handle = input.fileHandleForWriting
        writer.async { [process, writeLimit] in
            guard process.isRunning, let data = try? JSONSerialization.data(withJSONObject: message.body)
            else { return }
            // Otherwise, the messages for a server that has stopped reading would fill the memory.
            let timer = DispatchWorkItem { if process.isRunning { kill(process.processIdentifier, SIGKILL) } }
            DispatchQueue.global().asyncAfter(deadline: .now() + writeLimit, execute: timer)
            defer { timer.cancel() }
            // The end of the process has its own event.
            try? handle.write(contentsOf: Data("Content-Length: \(data.count)\r\n\r\n".utf8) + data)
        }
    }

    var isRunning: Bool { process.isRunning }
    func end() { if process.isRunning { kill(process.processIdentifier, SIGKILL) } }
}
