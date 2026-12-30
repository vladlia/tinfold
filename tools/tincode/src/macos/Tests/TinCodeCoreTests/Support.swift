import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

/// A folder with files, which is removed after the test.
@MainActor final class Project {
    let folder: String
    let stateFolder: URL
    let app: Workspaces
    let languageFile: String
    private let suite = "TinCodeTests.\(UUID().uuidString)"

    init(_ files: [String: String] = [:]) throws {
        let path = FileManager.default.temporaryDirectory.appendingPathComponent("tincode-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: path, withIntermediateDirectories: true)
        folder = try #require(Paths.canonical(path.path))
        let settings = Settings(store: try #require(UserDefaults(suiteName: suite)))
        settings.saveDelay = .milliseconds(40)
        stateFolder = URL(fileURLWithPath: folder + "-state")
        // No test starts a real server by accident.
        languageFile = folder + "-state/languages.json"
        app = Workspaces(
            folder: stateFolder, settings: settings,
            languages: LanguageSupport(folder: stateFolder, file: languageFile, folders: [folder + "/bin"]))
        for (name, text) in files { try write(name, text) }
    }

    isolated deinit {
        UserDefaults.standard.removePersistentDomain(forName: suite)
        chmod(folder, 0o755)
        try? FileManager.default.removeItem(atPath: folder)
        try? FileManager.default.removeItem(at: stateFolder)
    }

    func path(_ name: String) -> String { folder + "/" + name }

    func write(_ name: String, _ text: String) throws { try write(name, Data(text.utf8)) }

    func write(_ name: String, _ data: Data) throws {
        try FileManager.default.createDirectory(atPath: Paths.parent(path(name)), withIntermediateDirectories: true)
        try data.write(to: URL(fileURLWithPath: path(name)))
    }

    func read(_ name: String) throws -> String { try String(contentsOfFile: path(name), encoding: .utf8) }

    /// A window with one root.
    func workspace(_ root: String = "") throws -> Workspace {
        let workspace = app.add()
        try workspace.addRoot(folder + (root.isEmpty ? "" : "/" + root))
        return workspace
    }
}

extension Workspace {
    /// Types at the start of a file, as the page reports it.
    func type(_ text: String, in file: OpenFile) {
        let edit = TextBuffer.Edit(["version": file.buffer.version, "edits": [[0, 0, text, [0, 0, 0, 0]]]])!
        #expect(file.buffer.apply(edit))
        edited(file.buffer, reloaded: false)
    }

    func file(_ path: String) async throws -> OpenFile {
        try await open(path)
        return try #require(selected)
    }
}

@MainActor func wait(_ what: String, seconds: Int = 5, _ condition: () -> Bool) async throws {
    for _ in 0..<seconds * 50 {
        if condition() { return }
        try await Task.sleep(for: .milliseconds(20))
    }
    Issue.record("Timed out: \(what)")
}
