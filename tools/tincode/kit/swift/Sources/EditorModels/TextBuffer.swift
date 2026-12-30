import Foundation

/// The text of an open document. The editor's page has a copy, and sends each change of it here.
@MainActor public final class TextBuffer {
    /// The changes of one edit. All places refer to the text before it.
    public struct Edit {
        public struct Change {
            /// In UTF-16 code units from the start.
            let place: NSRange
            /// The same place in lines, which the page knows without a search.
            public let range: EditorRange
            public let text: String
        }

        let version: Int
        /// From the start of the text to its end.
        public let changes: [Change]
        /// Whether the app made it, because the file changed on disk.
        public let isReload: Bool

        public init?(_ message: Any?) {
            guard let message = message as? [String: Any], let version = message["version"] as? Int,
                let edits = message["edits"] as? [[Any]]
            else { return nil }
            self.version = version
            isReload = message["reloaded"] as? Bool ?? false
            var changes: [Change] = []
            for edit in edits {
                guard edit.count == 4, let from = edit[0] as? Int, let to = edit[1] as? Int, from >= 0, to >= from,
                    let text = edit[2] as? String, let lines = edit[3] as? [Int], lines.count == 4
                else { return nil }
                let range = EditorRange(
                    start: EditorPosition(line: lines[0], character: lines[1]),
                    end: EditorPosition(line: lines[2], character: lines[3]))
                changes.append(Change(place: NSRange(location: from, length: to - from), range: range, text: text))
            }
            self.changes = changes
        }
    }

    /// Where the reader is.
    public struct Place: Equatable {
        /// Counted from 1.
        public let line: Int
        /// Counted from 1, in UTF-16 code units.
        public let column: Int
        /// In UTF-16 code units from the start.
        public let cursor: Int
        public let scroll: Double

        public init(line: Int = 1, column: Int = 1, cursor: Int = 0, scroll: Double = 0) {
            self.line = line
            self.column = column
            self.cursor = cursor
            self.scroll = scroll
        }

        public init?(_ message: Any?) {
            guard let message = message as? [String: Any], let line = message["line"] as? Int,
                let column = message["column"] as? Int, let cursor = message["cursor"] as? Int,
                let scroll = message["scroll"] as? Double
            else { return nil }
            self.init(line: line, column: column, cursor: cursor, scroll: scroll)
        }
    }

    public let id: UUID
    /// A language ID of the protocol for language servers, such as `typescript`.
    public private(set) var language: String
    /// Counts the edits.
    public private(set) var version = 0
    public var place: Place
    /// Gets each edit after it, or nil if the whole text is new.
    public var onChange: ((Edit?) -> Void)?
    // It counts in UTF-16 like the page, so an edit doesn't have to search for its place.
    private let storage: NSMutableString

    public init(id: UUID = UUID(), text: String, language: String = "tinfold", place: Place = Place()) {
        self.id = id
        self.language = language
        self.place = place
        storage = NSMutableString(string: text)
    }

    /// A copy.
    public var text: String {
        var text = String(storage)
        text.makeContiguousUTF8()
        return text
    }

    /// Returns false if the edit doesn't belong to this version.
    public func apply(_ edit: Edit) -> Bool {
        guard edit.version == version, edit.changes.allSatisfy({ NSMaxRange($0.place) <= storage.length }) else {
            return false
        }
        for change in edit.changes.reversed() { storage.replaceCharacters(in: change.place, with: change.text) }
        version += 1
        onChange?(edit)
        return true
    }

    /// Only for a text that no page has. Returns false if the edits don't fit it.
    public func apply(_ edits: [EditorEdit]) -> Bool {
        guard let places = EditorEdit.places(of: edits, in: storage) else { return false }
        for (place, edit) in places { storage.replaceCharacters(in: place, with: edit.text) }
        version += 1
        onChange?(nil)
        return true
    }

    /// The name around the cursor, or an empty text.
    public var wordAtCursor: String { word(at: place.cursor) }

    /// The name around a position, or an empty text.
    public func word(at position: EditorPosition) -> String {
        LineTable(storage).offset(of: position).map(word) ?? ""
    }

    private static let word = try? NSRegularExpression(pattern: #"[\p{L}\p{N}_]+"#)

    private func word(at offset: Int) -> String {
        let cursor = min(offset, storage.length), line = storage.lineRange(for: NSRange(location: cursor, length: 0))
        let text = storage.substring(with: line) as NSString, column = cursor - line.location
        let words = Self.word?.matches(in: text as String, range: NSRange(location: 0, length: text.length))
        // The cursor can also be just behind the name.
        return words?.first { $0.range.location <= column && column <= NSMaxRange($0.range) }
            .map { text.substring(with: $0.range) } ?? ""
    }

    /// Only for a text that no page has.
    public func setLanguage(_ language: String) { self.language = language }

    /// Only for a text that no page has.
    public func replace(with text: String) {
        storage.setString(text)
        version += 1
        onChange?(nil)
    }
}

/// The editor on screen, for code that doesn't know the page.
@MainActor public protocol TextEditing: AnyObject {
    /// Waits for the edits that the page has already made. Returns false if the page doesn't answer.
    @discardableResult func flush() async -> Bool
    /// Changes the text as one step that can be undone. Returns false if someone has typed meanwhile.
    func replace(_ buffer: TextBuffer, with text: String) async -> Bool
    /// Makes the edits as one step that can be undone. Returns false if someone has typed meanwhile.
    /// The text doesn't have to be on screen.
    func apply(_ edits: [EditorEdit], to buffer: TextBuffer) async -> Bool
    /// Shows a position, at once or when the text gets on screen. `height` is how far below the top of the editor
    /// its line should be. Without one, the editor scrolls only if it must.
    func move(to position: EditorPosition, height: Double?, in buffer: TextBuffer)
    /// Highlights the text as another language.
    func setLanguage(_ language: String, of buffer: TextBuffer)
}
