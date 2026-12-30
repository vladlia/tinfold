import AppKit
import EditorModels
import Foundation
import Testing
import WebKit

@testable import TinCodeApp
@testable import TinCodeCore
@testable import TinCodeKit

/// A window with the real page, on a folder that is removed afterwards.
@MainActor final class Trial {
    let folder: String
    let app: Workspaces
    /// The app lives until it quits, so a task of a window can use it after the end of a test.
    private static var apps: [Workspaces] = []
    let delegate: AppDelegate
    let window: WorkspaceWindow
    private let suite = "TinCodeTests.\(UUID().uuidString)"
    var model: WindowModel { window.model }
    var workspace: Workspace { model.workspace }

    init(_ files: [String: String], _ script: [String: Any], languages others: [String: Any]) async throws {
        _ = NSApplication.shared
        let path = FileManager.default.temporaryDirectory.appendingPathComponent("tincode-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: path, withIntermediateDirectories: true)
        folder = try #require(Paths.canonical(path.path))
        for (name, text) in files { try text.write(toFile: folder + "/" + name, atomically: false, encoding: .utf8) }
        // The scripted server of the core's tests. No test starts another one.
        let state = URL(fileURLWithPath: folder + "-state"), languages = state.appendingPathComponent("languages.json")
        let server = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("fake-server.py").path
        try FileManager.default.createDirectory(at: state, withIntermediateDirectories: true)
        let argument = String(decoding: try JSONSerialization.data(withJSONObject: script), as: UTF8.self)
        let all = others.merging(["rust": ["command": ["/usr/bin/python3", server, argument]]]) { $1 }
        try JSONSerialization.data(withJSONObject: all)
            .write(to: languages)
        app = Workspaces(
            folder: state, settings: Settings(store: try #require(UserDefaults(suiteName: suite))),
            languages: LanguageSupport(folder: state, file: languages.path, folders: []))
        app.settings.autoSaves = false
        delegate = AppDelegate(app: app)
        Self.apps.append(app)
        NSApp.mainMenu = MainMenu.make(recent: delegate)
        let workspace = app.add()
        try workspace.addRoot(folder)
        window = try #require(delegate.window(of: workspace))
        try await wait("the page starts") { (try? await self.read("!!document.querySelector('.cm-content')")) == "true" }
    }

    func end() {
        for workspace in app.open { app.close(workspace) }
        UserDefaults.standard.removePersistentDomain(forName: suite)
        for path in [folder, folder + "-state"] { try? FileManager.default.removeItem(atPath: path) }
    }

    var web: WKWebView {
        get throws { try #require(model.editor.web) }
    }

    func read(_ script: String) async throws -> String {
        try await web.evaluateJavaScript("String(\(script))") as? String ?? ""
    }

    func open(_ name: String) async throws -> OpenFile {
        try await workspace.open(folder + "/" + name)
        let file = try #require(workspace.selected)
        try await shows(file)
        return file
    }

    /// Waits until the page has the text of a file on screen.
    func shows(_ file: OpenFile) async throws {
        try await wait("\(file.name) is on screen") {
            let shown = try await self.web.callAsyncJavaScript(
                "return [...document.querySelectorAll('.cm-line')].map(l => l.textContent).join('\\n')",
                contentWorld: .page) as? String
            return shown.map { !$0.isEmpty && file.buffer.text.hasPrefix($0) } == true
        }
    }

    func type(_ text: String) async throws {
        _ = try await web.callAsyncJavaScript(
            "document.querySelector('.cm-content').focus(); document.execCommand('insertText', false, text)",
            arguments: ["text": text], contentWorld: .page)
        await model.editor.flush()
    }

    func openWithServer(_ name: String) async throws -> OpenFile {
        let file = try await open(name)
        try await wait("the server") { self.workspace.languages.server(of: file)?.state == .ready }
        return file
    }

    func run(_ command: AppCommand) async throws {
        let action = try #require(model.action(for: command))
        await action()
    }

    /// Types over a part of the first line.
    func type(_ text: String, over part: Range<Int>) async throws {
        _ = try await web.evaluateJavaScript(
            "getSelection().setBaseAndExtent(...(() => { const line = document.querySelector('.cm-line');"
                + "const range = document.createRange(); range.setStart(line, 0);"
                + "const nodes = document.createTreeWalker(line, 4); const text = nodes.nextNode();"
                + "return [text, \(part.lowerBound), text, \(part.upperBound)] })()); 0")
        try await type(text)
    }

    func press(_ key: String) throws {
        try web.evaluateJavaScript(
            "document.querySelector('.cm-content').focus(); document.activeElement.dispatchEvent("
                + "new KeyboardEvent('keydown', {key: '\(key)', bubbles: true, cancelable: true})); 0",
            in: nil, in: .page, completionHandler: nil)
    }

    /// Sends the action of a menu item to the focused view.
    func menu(_ action: String) throws {
        let window = try #require(window.window), action = Selector((action))
        #expect(window.makeFirstResponder(try web))
        let target = try #require(window.firstResponder?.supplementalTarget(forAction: action, sender: nil) ?? window.firstResponder)
        #expect(target is EditorWebView)
        _ = (target as AnyObject).perform(action, with: nil)
    }

    func disk(_ name: String) throws -> String { try String(contentsOfFile: folder + "/" + name, encoding: .utf8) }
}

@MainActor func wait(_ what: String, _ condition: () async throws -> Bool) async throws {
    for _ in 0..<250 {
        if try await condition() { return }
        try await Task.sleep(for: .milliseconds(20))
    }
    Issue.record("Timed out: \(what)")
}

@MainActor func withTrial(
    _ files: [String: String], server script: [String: Any] = [:], languages: [String: Any] = [:],
    _ body: (Trial) async throws -> Void
) async throws {
    let trial = try await Trial(files, script, languages: languages)
    do { try await body(trial) } catch {
        trial.end()
        throw error
    }
    trial.end()
}
