import EditorModels
import Foundation

/// The code to show for a name, and its file.
public struct FoundSource {
    public let source: EditorSource
    public let file: OpenFile
}

extension Workspace {
    /// The declaration of the name at a position. With `definition`, also of locals, parameters and fields.
    /// Its file stays known to the server until `endPeek`.
    public func source(in file: OpenFile, at position: EditorPosition, definition: Bool, locator: EditorSourceLocator? = nil) async -> FoundSource? {
        guard let server = languages.server(of: file) else { return nil }
        if let locator {
            guard let source = await server.resolveSource(locator, in: file),
                let target = try? peek(source.path, from: server) else { return nil }
            return FoundSource(source: source, file: target)
        }
        if server.can(.source) {
            guard let source = await server.source(in: file, at: position, definition: definition),
                let target = try? peek(source.path, from: server)
            else { return nil }
            return FoundSource(source: source, file: target)
        }
        guard let place = await server.definitions(in: file, at: position).first,
            let target = try? peek(place.path, from: server)
        else { return nil }
        let symbols = await server.symbols(in: target)
        return FoundSource(source: Self.source(at: place.range.start, symbols, target, from: file), file: target)
    }

    /// The smallest symbol around a position, or the whole file.
    private static func source(
        at position: EditorPosition, _ symbols: [CodeSymbol], _ file: OpenFile, from origin: OpenFile
    ) -> EditorSource {
        let text = file.buffer.text, start = EditorPosition(line: 0, character: 0)
        let around = symbols.filter { $0.whole.range.start <= position && position <= $0.whole.range.end }
        // Symbols contain each other, so the last start is the innermost one, and the first end among equal ones.
        let symbol = around.max {
            ($0.whole.range.start, $1.whole.range.end) < ($1.whole.range.start, $0.whole.range.end)
        }
        if let symbol, let part = symbol.whole.range.withIndentation(in: text) {
            return EditorSource(
                name: symbol.name, path: file.path, inSameFile: file === origin, start: part.start, cursor: position,
                code: part.code)
        }
        return EditorSource(
            name: file.name, path: file.path, inSameFile: file === origin, start: start, cursor: position, code: text)
    }
}

extension EditorRange {
    /// The text of the range. It starts with the indentation of the first line, which the other lines have too.
    /// Nil if the range isn't in the text.
    fileprivate func withIndentation(in text: String) -> (start: EditorPosition, code: String)? {
        let lines = text.components(separatedBy: "\n")
        guard lines.indices.contains(end.line), start <= end, end.character <= lines[end.line].utf16.count,
            start.character <= lines[start.line].utf16.count
        else { return nil }
        let before = lines[start.line].utf16.prefix(start.character)
        let from = before.allSatisfy { $0 == 32 || $0 == 9 } ? 0 : start.character
        var part = Array(lines[start.line...end.line])
        // From the end first, because both can be on one line.
        part[part.count - 1] = String(decoding: part[part.count - 1].utf16.prefix(end.character), as: UTF16.self)
        part[0] = String(decoding: part[0].utf16.dropFirst(from), as: UTF16.self)
        return (EditorPosition(line: start.line, character: from), part.joined(separator: "\n"))
    }
}
