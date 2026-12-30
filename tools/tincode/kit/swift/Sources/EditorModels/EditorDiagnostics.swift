import Foundation

public struct EditorPosition: Codable, Sendable, Comparable {
    public let line: Int
    public let character: Int

    public init(line: Int, character: Int) {
        self.line = max(0, line)
        self.character = max(0, character)
    }

    public static func < (one: Self, other: Self) -> Bool {
        (one.line, one.character) < (other.line, other.character)
    }
}

public struct EditorRange: Codable, Sendable, Equatable {
    public let start: EditorPosition
    public let end: EditorPosition

    public init(start: EditorPosition, end: EditorPosition) {
        self.start = start
        self.end = end
    }
}

extension EditorPosition {
    /// As a language server reads it.
    public var message: [String: Int] { ["line": line, "character": character] }

    /// A position as a language server writes it.
    public init?(_ position: [String: Any]?) {
        guard let line = position?["line"] as? Int, let character = position?["character"] as? Int else { return nil }
        self.init(line: line, character: character)
    }
}

extension EditorRange {
    /// As a language server reads it.
    public var message: [String: Any] { ["start": start.message, "end": end.message] }

    /// A range as a language server writes it.
    public init?(_ range: [String: Any]) {
        guard let start = EditorPosition(range["start"] as? [String: Any]),
            let end = EditorPosition(range["end"] as? [String: Any])
        else { return nil }
        self.init(start: start, end: end)
    }
}

/// A change that a language server wants, such as a part of the formatting.
public struct EditorEdit: Codable, Sendable, Equatable {
    public let range: EditorRange
    public let text: String

    public init(range: EditorRange, text: String) {
        self.range = range
        self.text = text
    }

    public var bridgePayload: [Any] {
        [range.start.line, range.start.character, range.end.line, range.end.character, text]
    }

    /// The edits of a language server's answer. Nil if it failed, or if any edit is broken: they belong together.
    public static func list(_ answer: Any?) -> [EditorEdit]? {
        guard let answer = answer as? [[String: Any]] else { return nil }
        let edits = answer.compactMap { edit -> EditorEdit? in
            guard let range = (edit["range"] as? [String: Any]).flatMap(EditorRange.init),
                let text = edit["newText"] as? String
            else { return nil }
            return EditorEdit(range: range, text: text)
        }
        return edits.count == answer.count ? edits : nil
    }

    /// The edits with their places in `text`, from the last one to the first, so that none moves the next one.
    /// Nil if a place isn't in the text or two edits overlap: they were made for another text.
    static func places(of edits: [EditorEdit], in text: NSString) -> [(place: NSRange, edit: EditorEdit)]? {
        let lines = LineTable(text)
        var places: [(place: NSRange, edit: EditorEdit)] = []
        for edit in edits {
            guard let start = lines.offset(of: edit.range.start), let end = lines.offset(of: edit.range.end),
                start <= end
            else { return nil }
            places.append((NSRange(location: start, length: end - start), edit))
        }
        // Two texts for one place keep their order.
        let sorted = places.enumerated().sorted {
            ($0.element.place.location, $0.element.place.length, $0.offset)
                < ($1.element.place.location, $1.element.place.length, $1.offset)
        }.map(\.element)
        for (one, next) in zip(sorted, sorted.dropFirst()) where NSMaxRange(one.place) > next.place.location { return nil }
        return sorted.reversed()
    }

    /// `text` after the edits. Nil if they don't fit it.
    public static func apply(_ edits: [EditorEdit], to text: String) -> String? {
        let result = NSMutableString(string: text)
        guard let places = places(of: edits, in: result) else { return nil }
        for (place, edit) in places { result.replaceCharacters(in: place, with: edit.text) }
        return result as String
    }
}

/// Where each line of a text starts, in UTF-16 code units.
struct LineTable {
    private var starts = [0]
    private let length: Int

    init(_ text: NSString) {
        length = text.length
        while let last = starts.last {
            let found = text.range(of: "\n", options: .literal, range: NSRange(location: last, length: length - last))
            if found.location == NSNotFound { break }
            starts.append(NSMaxRange(found))
        }
    }

    /// Nil after the end of the line. The line after the last one is the end of the text, as many servers write it.
    func offset(of position: EditorPosition) -> Int? {
        if position.line == starts.count, position.character == 0 { return length }
        guard starts.indices.contains(position.line) else { return nil }
        let end = position.line + 1 < starts.count ? starts[position.line + 1] - 1 : length
        let offset = starts[position.line] + position.character
        return offset <= end ? offset : nil
    }
}

public struct EditorRelatedInfo: Codable, Sendable, Equatable {
    public let range: EditorRange?
    public let inSameFile: Bool
    public let fileName: String?
    public let line: Int?
    public let message: String

    public init(
        range: EditorRange?,
        inSameFile: Bool,
        fileName: String?,
        line: Int?,
        message: String
    ) {
        self.range = range
        self.inSameFile = inSameFile
        self.fileName = fileName
        self.line = line
        self.message = message
    }
}

extension EditorRelatedInfo {
    fileprivate init?(_ item: [String: Any], in file: URL) {
        guard let location = item["location"] as? [String: Any], let message = item["message"] as? String,
            let range = (location["range"] as? [String: Any]).flatMap(EditorRange.init),
            let target = (location["uri"] as? String).flatMap(URL.init(string:))
        else { return nil }
        self.init(
            range: range, inSameFile: target.path == file.path, fileName: target.lastPathComponent,
            line: range.start.line + 1, message: message)
    }
}

public struct EditorDiagnostic: Codable, Sendable, Equatable {
    /// Numbered as in the protocol for language servers.
    public enum Severity: Int, Codable, Sendable { case error = 1, warning, information, hint }

    /// How the text looks, besides the severity.
    public enum Tag: Int, Codable, Sendable { case unnecessary = 1, deprecated }

    public let range: EditorRange
    public let code: String?
    public let message: String
    public let severity: Severity
    public let tags: [Tag]
    public let related: [EditorRelatedInfo]

    public init(
        range: EditorRange,
        code: String?,
        message: String,
        severity: Severity = .error,
        tags: [Tag] = [],
        related: [EditorRelatedInfo] = []
    ) {
        self.range = range
        self.code = code
        self.message = message
        self.severity = severity
        self.tags = tags
        self.related = related
    }

    /// An item that a language server published for `file`.
    public init?(_ item: [String: Any], in file: URL) {
        guard let range = (item["range"] as? [String: Any]).flatMap(EditorRange.init),
            let message = item["message"] as? String
        else { return nil }
        let related = (item["relatedInformation"] as? [[String: Any]] ?? []).compactMap {
            EditorRelatedInfo($0, in: file)
        }
        self.init(
            range: range, code: item["code"].map { "\($0)" }, message: message,
            severity: (item["severity"] as? Int).flatMap(Severity.init) ?? .error,
            tags: (item["tags"] as? [Int] ?? []).compactMap(Tag.init), related: related)
    }

    /// Converts diagnostics into structured dictionaries safe to pass through
    /// `WKWebView.callAsyncJavaScript`.
    public static func bridgePayload(_ diagnostics: [EditorDiagnostic]) -> [[String: Any]] {
        diagnostics.map { diag in
            var dict: [String: Any] = [
                "startLine": diag.range.start.line,
                "startChar": diag.range.start.character,
                "endLine": diag.range.end.line,
                "endChar": diag.range.end.character,
                "message": diag.message,
                "severity": diag.severity.rawValue,
                "tags": diag.tags.map(\.rawValue),
            ]
            if let code = diag.code, !code.isEmpty {
                dict["code"] = code
            }
            dict["related"] = diag.related.map { rel -> [String: Any] in
                var item: [String: Any] = [
                    "inSameFile": rel.inSameFile,
                    "message": rel.message,
                ]
                if let range = rel.range {
                    item["startLine"] = range.start.line
                    item["startChar"] = range.start.character
                    item["endLine"] = range.end.line
                    item["endChar"] = range.end.character
                }
                if let fileName = rel.fileName {
                    item["fileName"] = fileName
                }
                if let line = rel.line {
                    item["line"] = line
                }
                return item
            }
            return dict
        }
    }
}
