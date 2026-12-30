import AppKit
import EditorModels
import SwiftUI

/// The code in the reader's editor or another file.
public struct SourceDocument: Equatable {
    public let text: String
    /// What the app calls the file. Nil for the code in the editor, if that has no name.
    public let file: String?
    public let language: String
    /// Where it is, as a short text for the reader.
    public let place: String

    public init(text: String, file: String? = nil, language: String = "tinfold", place: String) {
        self.text = text
        self.file = file
        self.language = language
        self.place = place
    }
}

/// A request from an editor page for the source of the name at a position.
public struct SourceRequest {
    let code: String
    public let position: EditorPosition
    /// Also finds locals, parameters and fields.
    public let definition: Bool
    public let locator: EditorSourceLocator?

    init?(_ message: Any?, code: String) {
        guard let message = message as? [String: Any], let line = message["line"] as? Int,
            let character = message["character"] as? Int
        else { return nil }
        locator = message["path"].flatMap { _ in
            try? JSONDecoder().decode(EditorSourceLocator.self, from: JSONSerialization.data(withJSONObject: message))
        }
        self.code = code
        position = EditorPosition(line: line, character: character)
        definition = message["definition"] as? Bool ?? false
    }

    /// Whether the position is already on the name that starts at `start`.
    func isOnName(at start: EditorPosition) -> Bool {
        let lines = code.components(separatedBy: "\n")
        guard position.line == start.line, position.character >= start.character,
            lines.indices.contains(position.line)
        else { return false }
        return lines[position.line].utf16.dropFirst(start.character).prefix(position.character - start.character)
            .allSatisfy { $0 == 95 || Character(UnicodeScalar($0) ?? " ").isLetter || (48...57).contains($0) }
    }
}

/// One source in the popup. Its code is a part of the document, without the common indentation.
public struct SourcePage: Identifiable, Equatable {
    public private(set) var id = UUID()
    let name: String
    let document: SourceDocument
    var place: String { document.place }
    let start: EditorPosition
    let indent: Int
    let code: String
    var cursor: EditorPosition
    /// Unknown until the reader leaves the page.
    var scroll: Double?
    /// How far the cursor's line is below the top. Nil if it isn't on screen.
    var height: Double?

    init(_ source: EditorSource, document: SourceDocument) {
        name = source.name
        self.document = document
        start = source.start
        let lines = source.code.components(separatedBy: "\n")
        let indent =
            lines.filter { !$0.allSatisfy(\.isWhitespace) }.map { $0.prefix { $0 == " " }.count }.min() ?? 0
        self.indent = indent
        code = lines.map { $0.dropFirst(min(indent, $0.prefix { $0 == " " }.count)) }.joined(separator: "\n")
        cursor = EditorPosition(line: 0, character: 0)
        cursor = pagePosition(source.cursor)
    }

    /// The module that this page is a part of, with the cursor at the same place.
    init(moduleOf page: SourcePage, name: String) {
        self.name = name
        document = page.document
        start = EditorPosition(line: 0, character: 0)
        indent = 0
        code = page.document.text
        cursor = page.filePosition(line: page.cursor.line, character: page.cursor.character)
    }

    var isModule: Bool { start == EditorPosition(line: 0, character: 0) && code == document.text }

    private func shift(_ line: Int) -> Int { indent + (line == 0 ? start.character : 0) }

    func filePosition(line: Int, character: Int) -> EditorPosition {
        EditorPosition(line: start.line + line, character: character + shift(line))
    }

    func pagePosition(_ position: EditorPosition) -> EditorPosition {
        let line = max(0, position.line - start.line)
        return EditorPosition(line: line, character: position.character - shift(line))
    }

    /// The same page as a new step in the history, with the cursor at another place.
    func visited(at cursor: EditorPosition) -> SourcePage {
        var copy = self
        copy.id = UUID()
        copy.cursor = cursor
        copy.scroll = nil
        return copy
    }

    func contains(_ position: EditorPosition) -> Bool {
        let lines = code.components(separatedBy: "\n")
        let line = position.line - start.line
        guard lines.indices.contains(line) else { return false }
        // Another declaration can be on the first or the last line.
        let character = position.character - (line == 0 ? start.character : 0)
        return character >= 0 && character <= lines[line].utf16.count + indent
    }
}

/// The pages of the source popup, with back and forward. All navigation stays in the popup.
@MainActor @Observable public final class SourceBrowser: Identifiable {
    public private(set) var pages: [SourcePage]
    public private(set) var index = 0
    /// Grows to fit larger pages and does not shrink, so the buttons stay in place.
    private(set) var size: CGSize
    @ObservationIgnored let host: any SourceHost

    public var page: SourcePage { pages[index] }
    var canGoBack: Bool { index > 0 }
    var canGoForward: Bool { index + 1 < pages.count }

    /// Starts with a source in `document`.
    public init(host: any SourceHost, source: EditorSource, in document: SourceDocument) {
        self.host = host
        let page = SourcePage(source, document: document)
        pages = [page]
        size = Self.size(of: page)
    }

    func go(_ offset: Int) {
        guard pages.indices.contains(index + offset) else { return }
        index += offset
    }

    func remember(cursor: EditorPosition, scroll: Double, height: Double?) {
        pages[index].cursor = cursor
        pages[index].scroll = scroll
        pages[index].height = height
    }

    /// Shows the same place in the app's editor. Nil if the app can't.
    var openInEditor: (() -> Void)? {
        host.openInEditor.map { open in
            { [self] in
                let page = page
                open(
                    page.document, page.filePosition(line: page.cursor.line, character: page.cursor.character),
                    page.height)
            }
        }
    }

    /// Goes to the source of the name at a position. False if it has none.
    func open(_ request: SourceRequest) async -> Bool {
        let from = page
        let position = from.filePosition(line: request.position.line, character: request.position.character)
        let source: EditorSource?
        if let locator = request.locator {
            source = await host.resolveSource(locator, from: from.document)
        } else {
            source = await host.source(in: from.document, at: position, definition: request.definition)
        }
        // The reader has asked for something else, or left the page.
        guard !Task.isCancelled, page.id == from.id else { return true }
        guard let source, let document = await host.document(of: source, from: from.document) else { return false }
        guard !Task.isCancelled, page.id == from.id else { return true }
        var next = SourcePage(source, document: document)
        // A definition on this page only moves the cursor.
        if request.definition, next.document == from.document, from.contains(source.cursor) {
            next = from.visited(at: from.pagePosition(source.cursor))
        }
        let samePage = next.document == from.document && next.start == from.start && next.code == from.code
        if samePage, !request.definition || request.isOnName(at: next.cursor) { return true }
        push(next)
        return true
    }

    /// Opens the module around the source on screen.
    func openModule() {
        guard !page.isModule else { return }
        let own = page.document.file == nil
        push(SourcePage(moduleOf: page, name: own ? page.place : URL(fileURLWithPath: page.place).lastPathComponent))
    }

    private func push(_ next: SourcePage) {
        pages.removeSubrange((index + 1)...)
        pages.append(next)
        index += 1
        let fit = Self.size(of: next)
        size = CGSize(width: max(size.width, fit.width), height: max(size.height, fit.height))
    }

    func hover(at place: EditorPosition) async -> EditorHover? {
        let page = page
        let position = page.filePosition(line: place.line, character: place.character)
        guard let info = await host.hover(in: page.document, at: position) else { return nil }
        let range = info.range.map {
            EditorRange(start: page.pagePosition($0.start), end: page.pagePosition($0.end))
        }
        return EditorHover(contents: info.contents, range: range)
    }

    func close() { host.close(self) }

    /// The size that shows all the code, up to most of the screen.
    private static func size(of page: SourcePage) -> CGSize {
        let screen = (NSApp.mainWindow?.screen ?? .main)?.visibleFrame.size ?? CGSize(width: 1200, height: 800)
        let lines = page.code.components(separatedBy: "\n")
        let letter = NSFont.monospacedSystemFont(ofSize: 14, weight: .regular).maximumAdvancement.width
        let numbers = String(page.start.line + lines.count).count
        let columns = lines.map(\.utf16.count).max() ?? 0
        return CGSize(
            width: min(max(ceil(CGFloat(columns + numbers) * letter) + 90, 740), screen.width * 0.85),
            height: min(max(ceil(CGFloat(lines.count) * 23.1) + 32, 220), screen.height * 0.75))
    }
}
