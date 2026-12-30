import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

/// The command of the scripted server.
func fakeServer(_ script: [String: Any]) throws -> [String] {
    let file = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
        .appendingPathComponent("fake-server.py").path
    let json = try JSONSerialization.data(withJSONObject: script, options: .sortedKeys)
    return ["/usr/bin/python3", file, String(decoding: json, as: UTF8.self)]
}

/// A project with a scripted server for Rust, which records what it gets.
@MainActor final class Trial {
    let project: Project
    let workspace: Workspace
    private(set) var asked: [Launch] = []
    var allows: Bool? = true
    private var log: String { project.folder + "-state/log" }

    init(_ files: [String: String] = ["a.rs": "one"], _ script: [String: Any] = [:]) throws {
        project = try Project(files)
        workspace = try project.workspace()
        workspace.languages.timing.restart = .milliseconds(20)
        try configure(["rust": ["command": try fakeServer(script.merging(["log": log]) { $1 })]])
    }

    /// Writes the reader's own file.
    func configure(_ languages: [String: Any]) throws {
        try JSONSerialization.data(withJSONObject: languages).write(to: URL(fileURLWithPath: project.languageFile))
    }

    func start() {
        workspace.languages.start { [weak self] launch, _ in
            self?.asked.append(launch)
            return self?.allows
        }
    }

    /// Opens a file and waits until its server is ready.
    func open(_ name: String = "a.rs") async throws -> (OpenFile, LanguageServer) {
        start()
        let file = try await workspace.file(project.path(name))
        try await wait("the server") { self.workspace.languages.server(of: file)?.state == .ready }
        return (file, try #require(workspace.languages.server(of: file)))
    }

    var lines: [String] {
        ((try? String(contentsOfFile: log, encoding: .utf8)) ?? "").split(separator: "\n").map(String.init)
    }
    var processes: [Int32] { lines.filter { $0.hasPrefix("process") }.compactMap { Int32($0.dropFirst(8)) } }

    func messages(_ method: String) -> [[String: Any]] {
        lines.compactMap { try? JSONSerialization.jsonObject(with: Data($0.utf8)) as? [String: Any] }
            .filter { $0["method"] as? String == method }.map { $0["params"] as? [String: Any] ?? [:] }
    }

    func end() async { await project.app.stopServers() }
}

let start = EditorPosition(line: 0, character: 0)
