import EditorModels
import WebKit

/// Calls the editor on screen. Does nothing while there is none.
@MainActor public final class EditorCommands: TextEditing {
    weak var web: WKWebView?
    weak var page: EditorPageView.Coordinator?

    public init() {}

    public func focus() { run("document.querySelector('.cm-content')?.focus()") }
    /// Moves to another error and opens its tip.
    public func jumpToDiagnostic(next: Bool) {
        web?.evaluateJavaScript("window.jumpToEditorDiagnostic?.(\(next))")
    }
    public func jumpToGitChange(next: Bool) { run("window.jumpToEditorGitChange?.(\(next))") }
    public func toggleInlineDiff() { run("window.toggleEditorInlineDiff?.()") }
    public func complete() { run("window.triggerEditorCompletion?.()") }
    public func showSignature() { run("window.triggerEditorSignature?.()") }
    public func showExpressionFunctions() { run("window.triggerEditorExpressionFunctions?.()") }
    public func showTypeFunctions() { run("window.triggerEditorTypeFunctions?.()") }
    public func showTypeInfo() { run("window.triggerEditorTypeInfo?.()") }
    public func showNotice(_ text: String) { run("window.showEditorNotice?.(text)", ["text": text]) }
    public func findSource(definition: Bool) { run("window.findEditorSource?.(\(definition))") }
    public func toggleErrorTooltip() { run("window.toggleEditorErrorTooltip?.()") }
    /// Sends Command and a key to the editor, which has its own bindings.
    public func press(_ key: String) { run("window.pressEditorKey?.(key)", ["key": key]) }

    private func run(_ script: String, _ arguments: [String: Any] = [:]) {
        guard let web else { return }
        web.window?.makeFirstResponder(web)
        web.callAsyncJavaScript(script, arguments: arguments, in: nil, in: .page, completionHandler: nil)
    }

    @discardableResult public func flush() async -> Bool {
        guard let web, page?.isReady == true else { return true }
        // The page answers after the messages that it has already sent. One that hangs must not stop the app.
        return await withCheckedContinuation { continuation in
            var waiting: CheckedContinuation<Bool, Never>? = continuation
            let finish = { (answered: Bool) in
                waiting?.resume(returning: answered)
                waiting = nil
            }
            let limit = Task {
                try? await Task.sleep(for: .seconds(1))
                finish(false)
            }
            web.callAsyncJavaScript("return 0", arguments: [:], in: nil, in: .page) { _ in
                // An error means that the page has ended, so it has no more edits to send.
                finish(true)
                limit.cancel()
            }
        }
    }

    public func replace(_ buffer: TextBuffer, with text: String) async -> Bool {
        let version = buffer.version
        if page?.shows(buffer) == true {
            // A place after the end means the end.
            let all = EditorRange(start: .init(line: 0, character: 0), end: .init(line: 1 << 30, character: 0))
            if let done = await edit(buffer, [EditorEdit(range: all, text: text)], isReload: true) { return done }
            // The page has ended. A new one gets the text from the buffer.
            guard buffer.version == version else { return false }
        }
        buffer.replace(with: text)
        return true
    }

    public func apply(_ edits: [EditorEdit], to buffer: TextBuffer) async -> Bool {
        let version = buffer.version
        if let page, page.isReady {
            page.add(buffer)
            if let done = await edit(buffer, edits, isReload: false) { return done }
        }
        // There is no page, or it has ended. A new one gets the text from the buffer.
        return buffer.version == version && buffer.apply(edits)
    }

    /// Nil if the page has ended.
    private func edit(_ buffer: TextBuffer, _ edits: [EditorEdit], isReload: Bool) async -> Bool? {
        let answer = try? await web?.callAsyncJavaScript(
            "return editEditorText(id, version, edits, isReload)",
            arguments: [
                "id": buffer.id.uuidString, "version": buffer.version, "edits": edits.map(\.bridgePayload),
                "isReload": isReload,
            ],
            contentWorld: .page)
        return answer.map { $0 as? Bool == true }
    }

    public func move(to position: EditorPosition, height: Double? = nil, in buffer: TextBuffer) {
        page?.move(to: position, height: height, in: buffer)
    }

    public func setLanguage(_ language: String, of buffer: TextBuffer) {
        buffer.setLanguage(language)
        guard let web, page?.shows(buffer) == true else { return }
        web.callAsyncJavaScript(
            "setEditorLanguage(id, language)", arguments: ["id": buffer.id.uuidString, "language": language],
            in: nil, in: .page, completionHandler: nil)
    }
}

/// Undo belongs to the text in the page, not to the web view.
final class EditorWebView: WKWebView {
    @objc func undo(_ sender: Any?) { evaluateJavaScript("window.undoEditor?.(); 0") }
    @objc func redo(_ sender: Any?) { evaluateJavaScript("window.redoEditor?.(); 0") }
}
