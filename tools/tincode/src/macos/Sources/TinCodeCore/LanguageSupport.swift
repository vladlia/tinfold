import Foundation

/// What all windows share about language servers: the reader's own file, `$PATH` and the answers about trust.
@MainActor public final class LanguageSupport {
    /// Approval scope — LSP server trust and Run execution trust are kept independent.
    public enum Purpose: String, Codable, Hashable, Sendable {
        case languageServer
        case runProgram
        case gitRepository
    }

    /// An answer of the reader. Another command or other options are another question.
    struct Decision: Codable, Hashable {
        let root: String
        let launch: Launch
        let isAllowed: Bool
        let purpose: Purpose

        init(root: String, launch: Launch, isAllowed: Bool, purpose: Purpose = .languageServer) {
            self.root = root
            self.launch = launch
            self.isAllowed = isAllowed
            self.purpose = purpose
        }

        enum CodingKeys: String, CodingKey { case root, launch, isAllowed, purpose }

        init(from decoder: Decoder) throws {
            let c = try decoder.container(keyedBy: CodingKeys.self)
            root = try c.decode(String.self, forKey: .root)
            launch = try c.decode(Launch.self, forKey: .launch)
            isAllowed = try c.decode(Bool.self, forKey: .isAllowed)
            purpose = try c.decodeIfPresent(Purpose.self, forKey: .purpose) ?? .languageServer
        }
    }

    private let file: String
    private let decisionsFile: URL
    private var decisions: [Decision]
    /// The folders of `$PATH`.
    let folders: Task<[String], Never>

    /// `folder` keeps the answers. `folders` replaces those of the shell.
    init(folder: URL, file: String? = nil, folders: [String]? = nil) {
        self.file = file ?? NSHomeDirectory() + "/.config/tincode/languages.json"
        decisionsFile = folder.appendingPathComponent("trust.json")
        decisions =
            (try? JSONDecoder().decode([Decision].self, from: Data(contentsOf: decisionsFile))) ?? []
        self.folders = Task.detached { folders ?? LoginShell.folders() }
    }

    func table(workspace: [String: LanguageTable.Entry]) throws -> LanguageTable {
        LanguageTable(user: try LanguageTable.read(file), workspace: workspace)
    }

    /// Nil if the reader hasn't answered yet.
    public func isAllowed(_ launch: Launch, in root: String, for purpose: Purpose = .languageServer) -> Bool? {
        decisions.first { $0.root == root && $0.launch == launch && $0.purpose == purpose }?.isAllowed
    }

    public func remember(_ isAllowed: Bool, _ launch: Launch, in root: String, for purpose: Purpose = .languageServer) {
        decisions.removeAll { $0.root == root && $0.launch == launch && $0.purpose == purpose }
        decisions.append(Decision(root: root, launch: launch, isAllowed: isAllowed, purpose: purpose))
        save()
    }

    /// The reader wants to be asked again.
    func forgetRefusals(in root: String, for purpose: Purpose = .languageServer) {
        decisions.removeAll { $0.root == root && $0.purpose == purpose && !$0.isAllowed }
        save()
    }

    private func save() {
        try? FileManager.default.createDirectory(
            at: decisionsFile.deletingLastPathComponent(), withIntermediateDirectories: true)
        // Without the file, the app only asks again.
        try? JSONEncoder().encode(decisions).write(to: decisionsFile, options: .atomic)
    }
}

/// Asks the shell for `$PATH`, because an app opened from Finder doesn't get it.
enum LoginShell {
    static func folders() -> [String] {
        let own = ProcessInfo.processInfo.environment
        // A terminal has passed it on already.
        let path = own["TERM"] == nil ? ask(own["SHELL"] ?? "/bin/zsh") : nil
        // A relative folder would find programs in the root.
        return (path ?? own["PATH"] ?? "").split(separator: ":").map(String.init).filter { $0.hasPrefix("/") }
    }

    static func ask(_ shell: String, limit: TimeInterval = 5) -> String? {
        let mark = "__tincode__", process = Process(), output = Pipe()
        process.executableURL = URL(fileURLWithPath: shell)
        // The files that a shell reads can print texts of their own. This works in fish too.
        process.arguments = ["-ilc", "echo \(mark); /usr/bin/printenv PATH; echo \(mark)"]
        process.standardInput = FileHandle.nullDevice
        process.standardOutput = output
        process.standardError = FileHandle.nullDevice
        guard (try? process.run()) != nil else { return nil }
        // Not until the end of the output, because a program that the shell starts can keep it open.
        let finished = DispatchSemaphore(value: 0)
        nonisolated(unsafe) var written = Data(), parts: [String] = []
        output.fileHandleForReading.readabilityHandler = { handle in
            let data = handle.availableData
            written += data
            parts = String(decoding: written, as: UTF8.self).components(separatedBy: mark + "\n")
            guard data.isEmpty || parts.count == 3 else { return }
            handle.readabilityHandler = nil
            finished.signal()
        }
        guard finished.wait(timeout: .now() + limit) == .success else {
            output.fileHandleForReading.readabilityHandler = nil
            if process.isRunning { kill(process.processIdentifier, SIGKILL) }
            return nil
        }
        return parts.count == 3 ? parts[1].trimmingCharacters(in: .newlines) : nil
    }
}
