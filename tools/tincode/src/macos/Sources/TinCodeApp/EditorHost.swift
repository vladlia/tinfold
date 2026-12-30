import EditorModels
import Foundation
import TinCodeCore
import TinCodeKit

/// Connects the editor on screen with the selected file and its language server.
extension WindowModel: CodeEditorHost {
    private var shown: TextBuffer {
        if let snapshot = workspace.selectedSnapshot { return snapshotBuffer(for: snapshot) }
        return workspace.selected?.buffer ?? emptyBuffer
    }
    private var server: LanguageServer? { workspace.selectedSnapshot == nil ? workspace.selected.flatMap(workspace.languages.server) : nil }
    private var report: LanguageServer.Report? { workspace.selectedSnapshot == nil ? workspace.selected.flatMap(workspace.languages.report) : nil }

    var revision: UUID { shown.id }
    var functionScopeKey: String? { workspace.selectedSnapshot == nil ? workspace.selected?.path : nil }
    var buffer: TextBuffer { shown }
    var openBuffers: Set<UUID> {
        var ids = Set(workspace.tabs.map(\.buffer.id))
        for snapshot in workspace.snapshots {
            if let buf = snapshotBuffers[snapshot.id] { ids.insert(buf.id) }
        }
        return ids
    }
    var vim: Bool { settings.vim }
    var activeDiagnostics: [EditorDiagnostic] { report?.diagnostics ?? [] }
    var diagnosticsRevision: Int { report?.revision ?? 0 }
    var triggers: EditorTriggers? { server?.triggers ?? EditorTriggers() }
    var errorTipKeys: String {
        [AppCommand.nextError, .previousError, .errorTip].map { "\($0.keys) \($0.label)" }.joined(separator: "    ")
    }
    private var isLocked: Bool {
        if workspace.selectedSnapshot != nil { return true }
        return workspace.selected.map { $0.readOnly != nil } ?? true
    }
    var decorations: [String: Any] { ["locked": isLocked] }
    var decorationKey: AnyHashable { isLocked }
    var editorIsActive: Bool {
        pane == .editor && (workspace.selected != nil || workspace.selectedSnapshot != nil)
            && naming == nil && !showingPalette && !showingBranchSwitcher && picker == nil && sheet == nil
    }
    var gitEnabled: Bool { true }
    var diffView: EditorDiffView {
        if let snapshot = workspace.selectedSnapshot {
            guard !snapshot.isBinaryOrTooLarge else { return .none }
            let rev = GitDiffRevision(
                repositoryID: snapshot.kind.repositoryID,
                repoPath: snapshot.kind.repoPath,
                bufferID: snapshotBuffer(for: snapshot).id,
                bufferVersion: 0,
                indexBlobID: nil,
                headID: nil)
            return .unified(baseText: snapshot.baseText, readOnly: true, revision: rev)
        }
        if let file = workspace.selected, workingDiffFiles.contains(file.id),
            let base = activeWorkingDiffBase, let rev = gitDiffRevision
        {
            return .unified(baseText: base, readOnly: false, revision: rev)
        }
        return .none
    }

    func editorGotFocus() {
        if picker != nil { closePicker() }
        if workspace.selected != nil || workspace.selectedSnapshot != nil { pane = .editor }
    }
    func editorMoved(in buffer: TextBuffer) {
        // A message about a scroll can come after the app has gone to another place.
        let isMove = buffer.place.cursor != place.cursor || lastFile != buffer.id
        place = buffer.place
        lastFile = buffer.id
        if isMove, let file = workspace.selected, file.buffer === buffer { workspace.cursorMoved(in: file) }
    }
    func editorChangedMode(_ mode: String?) { vimMode = mode }
    func editorChanged(_ buffer: TextBuffer, reloaded: Bool) {
        if buffer === shown { editorMoved(in: buffer) }
        workspace.edited(buffer, reloaded: reloaded)
        if let file = workspace.selected, file.buffer === buffer {
            scheduleGitHunkUpdate(for: file)
        }
    }
    func toggleBreakpoint(line: Int) {}
    func editorFailed(_ error: Error) { problem = error.localizedDescription }

    /// The server of the file with this text.
    private func ask<Answer>(
        _ buffer: TextBuffer, _ question: (LanguageServer, OpenFile) async -> Answer?
    ) async -> Answer? {
        guard let file = workspace.selected, file.buffer === buffer, let server else { return nil }
        return await question(server, file)
    }

    func completions(in buffer: TextBuffer, at position: EditorPosition, trigger: String?) async -> EditorCompletions {
        await ask(buffer) { await $0.completions(in: $1, at: position, trigger: trigger) } ?? EditorCompletions()
    }
    func expressionFunctions(in buffer: TextBuffer, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions? {
        await ask(buffer) { await $0.expressionFunctions(in: $1, at: position, range: range, query: query, scope: scope) }
    }
    func typeFunctions(in buffer: TextBuffer, at position: EditorPosition, query: String, scope: String) async -> EditorExpressionFunctions? {
        await ask(buffer) { await $0.typeFunctions(in: $1, at: position, query: query, scope: scope) }
    }
    func hover(in buffer: TextBuffer, at position: EditorPosition) async -> EditorHover? {
        await ask(buffer) { await $0.hover(in: $1, at: position) }
    }
    func signature(in buffer: TextBuffer, at position: EditorPosition) async -> EditorSignature? {
        await ask(buffer) { await $0.signature(in: $1, at: position) }
    }

    var navigates: Bool { true }
    var vimCommands: Set<EditorVimCommand> { Set(EditorVimCommand.allCases) }
    var tokensKey: AnyHashable? {
        server.flatMap { $0.can(.tokens) ? [AnyHashable(ObjectIdentifier($0)), $0.tokensRevision] : nil }
    }
    func tokens(in buffer: TextBuffer) async -> EditorTokens? { await ask(buffer) { await $0.tokens(in: $1) } }

    func handleVimCommand(_ command: EditorVimCommand) {
        switch command {
        case .typeDefinition: perform(.typeDefinition)
        case .typeFunctions: perform(.typeFunctions)
        case .references: perform(.references)
        case .fileSymbols: perform(.symbols)
        case .workspaceSymbols: perform(.workspaceSymbols)
        case .quickOpen: perform(.quickOpen)
        case .nextTab: perform(.nextTab)
        case .previousTab: perform(.previousTab)
        case .quickFix: perform(.quickFix)
        case .renameSymbol: perform(.renameSymbol)
        case .nextGitChange: perform(.nextGitChange)
        case .previousGitChange: perform(.previousGitChange)
        case .save:
            guard let file = activeFile else {
                if workspace.selectedSnapshot != nil { problem = "Snapshot tab is read-only." }
                return
            }
            enqueueFileAction { [self] in
                guard workspace.tabs.contains(where: { $0 === file }) else { return }
                guard file.readOnly == nil, file.status != .conflict else {
                    problem = "Can't save \(file.name)."
                    return
                }
                _ = await save(file)
            }
        case .closeTab:
            if let snapshot = workspace.selectedSnapshot {
                closeSnapshot(snapshot)
                return
            }
            guard let file = activeFile else { return }
            enqueueFileAction { [self] in
                guard workspace.tabs.contains(where: { $0 === file }) else { return }
                await close(file)
            }
        case .saveAndClose:
            guard let file = activeFile else {
                if workspace.selectedSnapshot != nil { problem = "Snapshot tab is read-only." }
                return
            }
            enqueueFileAction { [self] in
                guard workspace.tabs.contains(where: { $0 === file }) else { return }
                await saveAndClose(file)
            }
        }
    }

    func vimCommandRejected(_ message: String) { problem = message }

    // The peek has a `SourceHost` of its own, because `show` doesn't use this one.
    func document(_ code: String) -> SourceDocument { SourceDocument(text: code, place: "") }
    var sources: any SourceHost { NoSources() }
}

private struct NoSources: SourceHost {
    let vim = false
    func hover(in document: SourceDocument, at position: EditorPosition) async -> EditorHover? { nil }
    func source(in document: SourceDocument, at position: EditorPosition, definition: Bool) async -> EditorSource? {
        nil
    }
    func document(of source: EditorSource, from document: SourceDocument) async -> SourceDocument? { nil }
    func close(_ browser: SourceBrowser) {}
}
