import EditorModels
import Foundation

/// What an app gives to its `CodeEditor`.
@MainActor public protocol CodeEditorHost: AnyObject {
    /// The app calls the editor through this.
    var editor: EditorCommands { get }
    /// The ID of the text to show.
    var revision: UUID { get }
    /// Stable across reopenings of the same file.
    var functionScopeKey: String? { get }
    /// The text with the ID `revision`. The editor asks only if its page doesn't have the text yet.
    var buffer: TextBuffer { get }
    /// The IDs of the texts whose undo history the page keeps while another one is on screen.
    var openBuffers: Set<UUID> { get }
    var vim: Bool { get }
    var activeDiagnostics: [EditorDiagnostic] { get }
    /// Changes when new diagnostics arrive, even if they are the same. An edit can have removed their marks.
    var diagnosticsRevision: Int { get }
    /// Nil for the characters of Tinfold.
    var triggers: EditorTriggers? { get }
    /// The shortcuts in the error tip, or an empty text.
    var errorTipKeys: String { get }
    /// Locked text, a marked range, values beside lines and breakpoints. Empty without a debugger.
    var decorations: [String: Any] { get }
    /// Changes when `decorations` does. It must be cheap to make.
    var decorationKey: AnyHashable { get }
    /// Whether the app opens other files in this editor. Then a click with Command goes to a definition, and
    /// ⌃O and ⌃I in Vim mode call `go`.
    var navigates: Bool { get }
    /// Extra Vim commands this host handles. Empty leaves CodeMirror-vim defaults untouched.
    var vimCommands: Set<EditorVimCommand> { get }
    /// Changes when the page should ask for `tokens` again. Nil if there are none.
    var tokensKey: AnyHashable? { get }
    /// Whether the editor should have the keyboard focus.
    var editorIsActive: Bool { get }
    /// Opt-in Git editor integration (disabled by default so TinStudy stays untouched).
    var gitEnabled: Bool { get }
    var gitHunks: [GitHunk] { get }
    var gitHunksRevision: Int { get }
    var gitDiffRevision: GitDiffRevision? { get }
    var diffView: EditorDiffView { get }

    func editorGotFocus()
    /// After a move of the cursor or a scroll. The buffer has the new place.
    func editorMoved(in buffer: TextBuffer)
    /// The buffer has the new text and place. It isn't always the one on screen.
    func editorChanged(_ buffer: TextBuffer, reloaded: Bool)
    /// The mode of Vim, such as `insert`. Nil without Vim.
    func editorChangedMode(_ mode: String?)
    func toggleBreakpoint(line: Int)
    func editorFailed(_ error: Error)

    /// `trigger` is the character before the cursor, if it is one of `triggers`.
    func completions(in buffer: TextBuffer, at position: EditorPosition, trigger: String?) async -> EditorCompletions
    func expressionFunctions(in buffer: TextBuffer, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions?
    func typeFunctions(in buffer: TextBuffer, at position: EditorPosition, query: String, scope: String) async -> EditorExpressionFunctions?
    func hover(in buffer: TextBuffer, at position: EditorPosition) async -> EditorHover?
    func signature(in buffer: TextBuffer, at position: EditorPosition) async -> EditorSignature?
    /// The document on screen, with the text that the editor has now.
    func document(_ code: String) -> SourceDocument
    func tokens(in buffer: TextBuffer) async -> EditorTokens?
    /// Back in the history with -1, or forward with 1.
    func go(_ offset: Int)
    /// Runs an advertised Vim command on the active buffer.
    func handleVimCommand(_ command: EditorVimCommand)
    /// Reports an unsupported Vim Ex command form (e.g. `:w!`, ranges, filename arguments).
    func vimCommandRejected(_ message: String)
    var sources: any SourceHost { get }
    /// Shows the source of the name at a position, or its definition. False if it has none.
    func show(_ request: SourceRequest, in buffer: TextBuffer) async -> Bool
    /// Shows a source that the reader asked for. A definition in the text on screen only moves the cursor.
    func open(_ source: EditorSource, in document: SourceDocument, definition: Bool)
    func stageGitHunk(id: String, revision: GitDiffRevision)
    func unstageGitHunk(id: String, revision: GitDiffRevision)
    func openFullDiff()
}

extension CodeEditorHost {
    public var functionScopeKey: String? { nil }
    public var openBuffers: Set<UUID> { [revision] }
    public var diagnosticsRevision: Int { 0 }
    public var triggers: EditorTriggers? { nil }
    public func editorChangedMode(_ mode: String?) {}
    public func expressionFunctions(in buffer: TextBuffer, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions? {
        await sources.expressionFunctions(in: document(buffer.text), at: position, range: range, query: query, scope: scope)
    }
    public func typeFunctions(in buffer: TextBuffer, at position: EditorPosition, query: String, scope: String) async -> EditorExpressionFunctions? { nil }
    public func hover(in buffer: TextBuffer, at position: EditorPosition) async -> EditorHover? {
        await sources.hover(in: document(buffer.text), at: position)
    }
    public func signature(in buffer: TextBuffer, at position: EditorPosition) async -> EditorSignature? { nil }
    public var navigates: Bool { false }
    public var vimCommands: Set<EditorVimCommand> { [] }
    public var tokensKey: AnyHashable? { nil }
    public func tokens(in buffer: TextBuffer) async -> EditorTokens? { nil }
    public func go(_ offset: Int) {}
    public func handleVimCommand(_ command: EditorVimCommand) {}
    public func vimCommandRejected(_ message: String) {}
    public func open(_ source: EditorSource, in document: SourceDocument, definition: Bool) {}
    public var gitEnabled: Bool { false }
    public var gitHunks: [GitHunk] { [] }
    public var gitHunksRevision: Int { 0 }
    public var gitDiffRevision: GitDiffRevision? { nil }
    public var diffView: EditorDiffView { .none }
    public func stageGitHunk(id: String, revision: GitDiffRevision) {}
    public func unstageGitHunk(id: String, revision: GitDiffRevision) {}
    public func openFullDiff() {}

    /// Shows everything but a definition in the same text with `open`.
    public func show(_ request: SourceRequest, in buffer: TextBuffer) async -> Bool {
        let sources = sources, document = document(buffer.text)
        // An answer must not reach an app that has moved on.
        func isCurrent() -> Bool { !Task.isCancelled && revision == buffer.id }
        let source: EditorSource?
        if let locator = request.locator {
            source = await sources.resolveSource(locator, from: document)
        } else {
            source = await sources.source(in: document, at: request.position, definition: request.definition)
        }
        guard isCurrent() else { return true }
        guard let source else { return false }
        if request.definition, source.inSameFile {
            editor.move(to: source.cursor, in: buffer)
        } else if let target = await sources.document(of: source, from: document), isCurrent() {
            open(source, in: target, definition: request.definition)
        }
        return true
    }
}

/// Answers questions about documents, for the editor and the source popup.
@MainActor public protocol SourceHost {
    var vim: Bool { get }
    func expressionFunctions(in document: SourceDocument, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions?
    func resolveSource(_ locator: EditorSourceLocator, from document: SourceDocument) async -> EditorSource?
    func hover(in document: SourceDocument, at position: EditorPosition) async -> EditorHover?
    /// With `definition`, also finds locals, parameters and fields.
    func source(in document: SourceDocument, at position: EditorPosition, definition: Bool) async -> EditorSource?
    /// The document that contains a source found from `document`. Nil if it can't be read.
    func document(of source: EditorSource, from document: SourceDocument) async -> SourceDocument?
    func close(_ browser: SourceBrowser)
    /// Opens a document in the editor, with the line that far below the top. Nil if the app can't.
    var openInEditor: ((SourceDocument, EditorPosition, _ height: Double?) -> Void)? { get }
}

extension SourceHost {
    public func expressionFunctions(in document: SourceDocument, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions? { nil }
    public func resolveSource(_ locator: EditorSourceLocator, from document: SourceDocument) async -> EditorSource? { nil }
    public var openInEditor: ((SourceDocument, EditorPosition, _ height: Double?) -> Void)? { nil }
}
