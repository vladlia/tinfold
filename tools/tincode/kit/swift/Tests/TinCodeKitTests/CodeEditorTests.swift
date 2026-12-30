import AppKit
import EditorModels
import SwiftUI
import Testing

@testable import TinCodeKit

/// An app without a debugger.
@MainActor @Observable private final class Host: CodeEditorHost {
    /// Records the questions. It has only the answer that a test sets.
    struct NoSources: SourceHost {
        let host: Host
        let vim = false
        func expressionFunctions(
            in: SourceDocument, at: EditorPosition, range: EditorRange?, query: String, scope: String
        ) async -> EditorExpressionFunctions? {
            host.asked.append("functions " + scope)
            return nil
        }
        func hover(in: SourceDocument, at: EditorPosition) async -> EditorHover? {
            host.asked.append("type")
            return nil
        }
        func source(in: SourceDocument, at: EditorPosition, definition: Bool) async -> EditorSource? {
            host.asked.append(definition ? "definition" : "source")
            return host.answer
        }
        func document(of: EditorSource, from document: SourceDocument) async -> SourceDocument? {
            await withCheckedContinuation { host.pending = $0 }
            return document
        }
        func close(_ browser: SourceBrowser) {}
    }

    let editor = EditorCommands()
    var revision: UUID { buffer.id }
    var buffer = TextBuffer(text: "")
    var asked: [String] = []
    var answer: EditorSource?
    /// The file of an answer, which waits until the test resumes this.
    var pending: CheckedContinuation<Void, Never>?
    var opened = 0
    var line = 0
    var vim = false
    var failure: String?
    var activeDiagnostics: [EditorDiagnostic] = []
    let errorTipKeys = ""
    let decorations: [String: Any] = [:]
    let decorationKey = AnyHashable(0)
    let editorIsActive = false
    var sources: any SourceHost { NoSources(host: self) }

    func editorGotFocus() {}
    func editorMoved(in buffer: TextBuffer) { line = buffer.place.line }
    func editorChanged(_ buffer: TextBuffer, reloaded: Bool) { line = buffer.place.line }
    func toggleBreakpoint(line: Int) {}
    func editorFailed(_ error: Error) { failure = "\(error)" }
    func completions(in: TextBuffer, at: EditorPosition, trigger: String?) async -> EditorCompletions { .init() }
    func document(_ code: String) -> SourceDocument { SourceDocument(text: code, place: "") }
    func open(_ source: EditorSource, in document: SourceDocument, definition: Bool) { opened += 1 }
}

@MainActor
@Test func anotherHostGetsItsOwnEditor() throws {
    _ = NSApplication.shared
    let first = Host(), second = Host()
    let view = NSHostingView(rootView: CodeEditor(host: first))
    view.frame = NSRect(x: 0, y: 0, width: 400, height: 300)
    view.layoutSubtreeIfNeeded()
    let web = try #require(first.editor.web)
    first.vim = true
    view.rootView = CodeEditor(host: first)
    view.layoutSubtreeIfNeeded()
    #expect(first.editor.web === web, "The same host keeps its editor")
    view.rootView = CodeEditor(host: second)
    view.layoutSubtreeIfNeeded()
    #expect(second.editor.web != nil && second.editor.web !== web)
}

@MainActor
@Test func aHostNeedsNoDebuggerAndControlsVim() async throws {
    _ = NSApplication.shared
    let host = Host()
    host.vim = true
    let view = NSHostingView(rootView: CodeEditor(host: host))
    view.frame = NSRect(x: 0, y: 0, width: 400, height: 300)
    view.layoutSubtreeIfNeeded()
    let web = try #require(host.editor.web)
    func waitForVim(_ on: Bool) async throws -> Bool {
        for _ in 0..<200 {
            view.layoutSubtreeIfNeeded()
            let found = try await web.evaluateJavaScript(
                "document.querySelector('.cm-content') ? !!document.querySelector('.cm-vimMode') : null")
            if found as? Bool == on { return true }
            try await Task.sleep(for: .milliseconds(25))
        }
        return false
    }
    #expect(try await waitForVim(true))
    host.vim = false
    #expect(try await waitForVim(false))
    #expect(host.failure == nil)
}

/// What the Vim cheat sheet promises.
@MainActor
@Test func vimCommandsWork() async throws {
    _ = NSApplication.shared
    let host = Host()
    host.vim = true
    host.buffer = TextBuffer(text: "fun one() {}\nfun two() {}\nlet a = \"text\";")
    host.activeDiagnostics = [1, 2].map {
        let start = EditorPosition(line: $0, character: 0), end = EditorPosition(line: $0, character: 3)
        return EditorDiagnostic(range: EditorRange(start: start, end: end), code: nil, message: "Wrong")
    }
    let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 500, height: 300), styleMask: [.titled], backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    let view = NSHostingView(rootView: CodeEditor(host: host).environment(\.showsHotKeys, true))
    window.contentView = view
    window.orderBack(nil)
    defer { window.close() }
    window.contentView?.layoutSubtreeIfNeeded()
    let web = try #require(host.editor.web)

    func wait(_ what: String, _ condition: () async throws -> Bool) async throws {
        for _ in 0..<200 {
            if try await condition() { return }
            try await Task.sleep(for: .milliseconds(25))
        }
        Issue.record("Timed out: \(what)")
    }
    func has(_ selector: String) async throws -> Bool {
        try await web.evaluateJavaScript("!!document.querySelector('\(selector)')") as? Bool == true
    }
    func type(_ keys: String...) async throws {
        for key in keys {
            _ = try await web.callAsyncJavaScript(
                """
                document.querySelector(".cm-content").dispatchEvent(
                  new KeyboardEvent("keydown", {key, bubbles: true, cancelable: true}))
                """, arguments: ["key": key], contentWorld: .page)
        }
    }

    try await wait("errors appear") { try await has(".cm-lintRange-error") }
    for (keys, question) in [(["g", "d"], "definition"), (["g", "D"], "source"), (["K"], "type")] {
        host.asked = []
        for key in keys { try await type(key) }
        try await wait(question) { host.asked == [question] }
    }
    host.asked = []
    // Give the popup enough variable-height results for multiple pages.
    _ = try await web.evaluateJavaScript("""
        const resolve = window.resolveEditorFunctions
        window.resolveEditorFunctions = (id, info, scope) => resolve(id, {
            status: 'complete', truncated: true, totalMatched: 100, type: 'usize',
            items: Array.from({length: 40}, (_, i) => ({
                id: String(i), tier: scope, name: 'f', signature: 'fun f(x: usize)',
                matchParam: [6,14], doc: i % 2 ? 'documentation' : ''
            }))
        }, scope)
        0
        """)
    try await type("g", "h")
    try await wait("gh") { host.asked.count == 1 }
    let prior = FunctionScopes().choice(for: nil)
    defer { FunctionScopes().select(prior, for: nil) }
    #expect(host.asked == ["functions " + prior])
    host.asked = []
    func hintsVisible() async throws -> Bool {
        try await web.evaluateJavaScript("""
            ['kbd', 'footer'].every(tag => document.querySelector('.tm-functions ' + tag).offsetHeight > 0)
            """) as? Bool == true
    }
    try await wait("first result") { try await has(".tm-functions [aria-selected=true]") }
    #expect(try await hintsVisible())
    let paged = try await web.evaluateJavaScript("""
        (() => {
            const input = document.querySelector('.tm-functions input')
            const rows = [...document.querySelectorAll('.tm-functions div button')]
            function page(key) {
                input.dispatchEvent(new KeyboardEvent('keydown', {key, bubbles:true}))
                return rows.findIndex(row => row.getAttribute('aria-selected') === 'true')
            }
            const first = page('PageDown')
            for (let i = 0; i < rows.length; i++) page('PageDown')
            const last = page('PageDown')
            for (let i = 0; i < rows.length; i++) page('PageUp')
            return first > 1 && first < last && last === rows.length - 1 &&
                page('PageUp') === 0 && document.activeElement === input
        })()
        """)
    #expect(paged as? Bool == true)
    view.rootView = CodeEditor(host: host).environment(\.showsHotKeys, false)
    try await wait("hide shortcuts") { try await !hintsVisible() }
    for reverse in [false, true] {
        _ = try await web.evaluateJavaScript("""
            document.querySelector('.tm-functions input').dispatchEvent(
                new KeyboardEvent('keydown', {key:'Tab', shiftKey:\(reverse), bubbles:true}))
            """)
        try await wait("switch scope") { host.asked.count == (reverse ? 2 : 1) }
    }
    #expect(host.asked.first != "functions " + prior)
    #expect(host.asked.last == "functions " + prior)
    // The test window is ordered behind the app, so :focus can be false.
    let active = try await web.evaluateJavaScript("document.activeElement === document.querySelector('.tm-functions input')")
    #expect(active as? Bool == true)
    _ = try await web.evaluateJavaScript("""
        document.querySelector('.tm-functions input').dispatchEvent(
            new KeyboardEvent('keydown', {key:'Escape', bubbles:true}))
        """)
    #expect(try await !has(".tm-functions"))
    try await type("]", "d")
    try await wait("]d") { host.line == 2 }
    try await type("]", "d")
    try await wait("]d again") { host.line == 3 }
    try await type("[", "d")
    try await wait("[d") { host.line == 2 }
    try await wait("[d opens the tip") { try await has(".tm-diag-floating") }
    try await type("g", "l")
    try await wait("gl closes the tip") { try await !has(".tm-diag-floating") }

    for (keys, code) in [
        (["g", "c", "c"], "fun one() {}\n// fun two() {}\nlet a = \"text\";"),
        (["u"], "fun one() {}\nfun two() {}\nlet a = \"text\";"),
        (["d", "d"], "fun one() {}\nlet a = \"text\";"),
        (["$", "h", "d", "i", "\""], "fun one() {}\nlet a = \"\";"),
        (["g", "g", "d", "a", "{"], "fun one() \nlet a = \"\";"),
        (["0", "d", "i", "w"], " one() \nlet a = \"\";"),
    ] {
        for key in keys { try await type(key) }
        try await wait(keys.joined()) { host.buffer.text == code }
        #expect(host.buffer.text == code, "\(keys.joined())")
    }
}

@MainActor
@Test func aLateAnswerDoesNotReachAClosedEditor() async throws {
    _ = NSApplication.shared
    for closes in [false, true] {
        let host = Host()
        host.answer = EditorSource([
            "name": "f", "path": "f.tin", "inSameFile": false, "line": 0, "character": 0,
            "cursorLine": 0, "cursorCharacter": 0, "code": "fun f() {}",
        ])
        let view = NSHostingView(rootView: CodeEditor(host: host))
        view.frame = NSRect(x: 0, y: 0, width: 400, height: 300)
        view.layoutSubtreeIfNeeded()
        for _ in 0..<200 where host.pending == nil {
            if host.asked.isEmpty { host.editor.findSource(definition: false) }
            try await Task.sleep(for: .milliseconds(25))
        }
        try #require(host.pending != nil)
        if closes {
            view.rootView = CodeEditor(host: Host())
            view.layoutSubtreeIfNeeded()
        }
        // The loop above can ask more than once, and each question cancels the one before it.
        for _ in 0..<(closes ? 8 : 200) where host.opened == 0 {
            host.pending?.resume()
            host.pending = nil
            try await Task.sleep(for: .milliseconds(25))
        }
        #expect(host.opened == (closes ? 0 : 1))
    }
}

@MainActor
@Test func anyKeyReachesTheEditor() async throws {
    _ = NSApplication.shared
    let host = Host()
    let view = NSHostingView(rootView: CodeEditor(host: host))
    view.frame = NSRect(x: 0, y: 0, width: 400, height: 300)
    view.layoutSubtreeIfNeeded()
    let web = try #require(host.editor.web)
    for _ in 0..<200 {
        if try await web.evaluateJavaScript("!!document.querySelector('.cm-content')") as? Bool == true { break }
        try await Task.sleep(for: .milliseconds(25))
    }
    _ = try await web.evaluateJavaScript("window.keys = ''; addEventListener('keydown', e => keys += e.key, true); 0")
    for key in ["f", "'", "\\"] { host.editor.press(key) }
    try await Task.sleep(for: .milliseconds(200))
    #expect(try await web.evaluateJavaScript("keys") as? String == "f'\\")
}

@Test func functionScopesFollowFiles() throws {
    let suite = UUID().uuidString
    let defaults = try #require(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    let scopes = FunctionScopes(defaults: defaults)
    #expect(scopes.choice(for: "a/main.tin") == "all")
    scopes.select("workspace", for: "a/main.tin")
    #expect(scopes.choice(for: "b/main.tin") == "workspace")
    scopes.select("std", for: "c/main.tin")
    #expect(scopes.choice(for: "b/main.tin") == "std")
    #expect(FunctionScopes(defaults: defaults).choice(for: "a/main.tin") == "workspace")
    #expect(scopes.choice(for: nil) == "std")
    scopes.select("all", for: "b/main.tin")
    scopes.select("local", for: "c/main.tin")
    #expect(scopes.choice(for: "b/main.tin") == "all")
}

@Test @MainActor func vimCtrlDPagesDownWithoutDeleting() async throws {
    _ = NSApplication.shared
    let lines = (1...120).map { "line \($0)" }.joined(separator: "\n")
    let host = Host()
    host.vim = true
    host.buffer = TextBuffer(text: lines)
    let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 500, height: 300), styleMask: [.titled], backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.contentView = NSHostingView(rootView: CodeEditor(host: host))
    window.orderBack(nil)
    defer { window.close() }
    window.contentView?.layoutSubtreeIfNeeded()
    let web = try #require(host.editor.web)
    for _ in 0..<200 {
        if try await web.evaluateJavaScript("!!document.querySelector('.cm-content')") as? Bool == true { break }
        try await Task.sleep(for: .milliseconds(25))
    }
    _ = try await web.evaluateJavaScript("""
        document.querySelector('.cm-content').focus()
        document.querySelector('.cm-content').dispatchEvent(
            new KeyboardEvent('keydown', {key: 'd', ctrlKey: true, bubbles: true, cancelable: true}))
        0
        """)
    for _ in 0..<120 {
        if host.buffer.place.line > 1 { break }
        try await Task.sleep(for: .milliseconds(25))
    }
    #expect(host.buffer.text == lines)
    #expect(host.buffer.place.line > 1)
}
