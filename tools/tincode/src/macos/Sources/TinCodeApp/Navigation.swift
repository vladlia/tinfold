import EditorModels
import Foundation
import TinCodeCore
import TinCodeKit

/// Definitions, the peek and the history.
extension WindowModel {
    /// Where the cursor is.
    var cursor: EditorPosition { EditorPosition(line: place.line - 1, character: place.column - 1) }

    /// The path in its root, or the whole path.
    func shortPath(_ path: String) -> String {
        guard let root = workspace.tree(of: path)?.root else { return path }
        return String(path.dropFirst(root.count + 1))
    }

    func go(_ offset: Int) { Task { await jump { try await workspace.go(offset) } } }

    /// Opens a place that a server named, in a preview tab.
    func open(_ location: FileLocation, from server: LanguageServer) async {
        await jump { try await workspace.open(location.path, preview: true, at: location.range.start, from: server) }
    }

    /// Opens something and gives the editor the focus.
    func jump(_ action: () async throws -> Void) async {
        await attempt(action)
        if problem == nil { focusEditor() }
    }

    /// Answers `CodeEditor`. False if the name has no definition or source.
    func show(_ request: SourceRequest, in buffer: TextBuffer) async -> Bool {
        guard let file = workspace.selected, file.buffer === buffer else { return true }
        // A key of Vim mode and a click don't go through the menu, which would be off.
        if let reason = obstacle(to: request.definition ? .definition : .peek) {
            problem = reason
            return true
        }
        guard let server = workspace.languages.server(of: file) else { return true }
        if let locator = request.locator, request.definition {
            let place = FileLocation(
                path: locator.path, range: EditorRange(start: locator.position, end: locator.position))
            await open(place, from: server)
            return true
        }
        if request.definition { return await showDefinition(at: request.position, in: file, server) }
        let found = await workspace.source(in: file, at: request.position, definition: false, locator: request.locator)
        guard !Task.isCancelled, workspace.selected === file, sheet == nil else {
            if sheet == nil { workspace.endPeek() }
            return true
        }
        guard let found else { return false }
        sheet = .peek(
            SourceBrowser(host: PeekSources(model: self, server: server), source: found.source, in: document(of: found.file)))
        return true
    }

    private func showDefinition(at position: EditorPosition, in file: OpenFile, _ server: LanguageServer) async -> Bool {
        let found = await server.definitions(in: file, at: position)
        guard !Task.isCancelled, workspace.selected === file else { return true }
        if found.count > 1 {
            showUses(UseSearch(title: "Definitions of \(file.buffer.wordAtCursor)", server: server) { found })
        } else if let place = found.first {
            await open(place, from: server)
        }
        return !found.isEmpty
    }

    func showTypeDefinition(in file: OpenFile) async {
        await editor.flush()
        guard workspace.selected === file, let server = workspace.languages.server(of: file) else { return }
        let found = await server.typeDefinitions(in: file, at: cursor)
        guard !Task.isCancelled, workspace.selected === file else { return }
        if found.count > 1 {
            showUses(UseSearch(title: "Type Definitions of \(file.buffer.wordAtCursor)", server: server) { found })
        } else if let place = found.first {
            await open(place, from: server)
        } else {
            editor.showNotice("No type definition here.")
        }
    }

    fileprivate func document(of file: OpenFile) -> SourceDocument {
        SourceDocument(
            text: file.buffer.text, file: file.path, language: file.buffer.language, place: shortPath(file.path))
    }
}

/// Answers the questions of the peek about any file that it shows.
private struct PeekSources: SourceHost {
    let model: WindowModel
    let server: LanguageServer

    var vim: Bool { model.vim }

    private func file(of document: SourceDocument) -> OpenFile? {
        document.file.flatMap { try? model.workspace.peek($0, from: server) }
    }

    func expressionFunctions(in document: SourceDocument, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions? {
        guard let file = file(of: document) else { return nil }
        return await server.expressionFunctions(in: file, at: position, range: range, query: query, scope: scope)
    }

    func resolveSource(_ locator: EditorSourceLocator, from document: SourceDocument) async -> EditorSource? {
        guard let file = file(of: document) else { return nil }
        return await server.resolveSource(locator, in: file)
    }

    func hover(in document: SourceDocument, at position: EditorPosition) async -> EditorHover? {
        guard let file = file(of: document) else { return nil }
        return await server.hover(in: file, at: position)
    }

    func source(in document: SourceDocument, at position: EditorPosition, definition: Bool) async -> EditorSource? {
        guard let file = file(of: document) else { return nil }
        let found = await model.workspace.source(in: file, at: position, definition: definition)
        // The answer can come after the end of the peek, and would keep its file open.
        if model.sheet == nil { model.workspace.endPeek() }
        return found?.source
    }

    func document(of source: EditorSource, from document: SourceDocument) async -> SourceDocument? {
        guard model.sheet != nil else { return nil }
        return (try? model.workspace.peek(source.path, from: server)).map(model.document)
    }

    func close(_ browser: SourceBrowser) {
        if case .peek(let shown)? = model.sheet, shown === browser { model.sheet = nil }
    }

    var openInEditor: ((SourceDocument, EditorPosition, _ height: Double?) -> Void)? {
        { document, position, height in
            guard let path = document.file else { return }
            model.sheet = nil
            Task {
                await model.jump {
                    try await model.workspace.open(path, preview: true, at: position, height: height, from: server)
                }
            }
        }
    }
}
