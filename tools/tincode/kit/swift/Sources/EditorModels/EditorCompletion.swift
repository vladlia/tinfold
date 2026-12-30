import Foundation

public struct EditorCompletion: Codable, Sendable, Equatable {
    public let label: String
    public let kind: Int
    public let detail: String?
    public let insertText: String
    public let replaceRange: EditorRange?
    /// What the typed text is compared with, if it isn't the label.
    public let filterText: String?
    public let sortText: String?
    /// Changes elsewhere in the file, such as a new import.
    public let furtherEdits: [EditorEdit]

    public init(
        label: String,
        kind: Int = 1,
        detail: String? = nil,
        insertText: String? = nil,
        replaceRange: EditorRange? = nil,
        filterText: String? = nil,
        sortText: String? = nil,
        furtherEdits: [EditorEdit] = []
    ) {
        self.label = label
        self.kind = kind
        self.detail = detail
        self.insertText = insertText ?? label
        self.replaceRange = replaceRange
        self.filterText = filterText
        self.sortText = sortText
        self.furtherEdits = furtherEdits
    }

    /// The items of a language server's answer.
    public static func list(_ answer: Any?) -> [EditorCompletion] {
        let items = (answer as? [String: Any])?["items"] ?? answer
        return (items as? [[String: Any]] ?? []).compactMap(Self.init)
    }

    private init?(_ item: [String: Any]) {
        guard let label = item["label"] as? String, !label.isEmpty else { return nil }
        let edit = item["textEdit"] as? [String: Any]
        let range = (edit?["range"] as? [String: Any]).flatMap(EditorRange.init)
        let edited = range == nil ? nil : edit?["newText"] as? String
        self.init(
            label: label, kind: item["kind"] as? Int ?? 1, detail: item["detail"] as? String,
            insertText: edited ?? item["insertText"] as? String, replaceRange: edited == nil ? nil : range,
            filterText: item["filterText"] as? String, sortText: item["sortText"] as? String,
            furtherEdits: EditorEdit.list(item["additionalTextEdits"]) ?? [])
    }

    public static func bridgePayload(_ items: [EditorCompletion]) -> [[String: Any]] {
        items.map { item in
            var dict: [String: Any] = [
                "label": item.label,
                "kind": item.kind,
                "insertText": item.insertText,
            ]
            if let detail = item.detail, !detail.isEmpty {
                dict["detail"] = detail
            }
            if let filter = item.filterText { dict["filterText"] = filter }
            if let sort = item.sortText { dict["sortText"] = sort }
            if !item.furtherEdits.isEmpty { dict["furtherEdits"] = item.furtherEdits.map(\.bridgePayload) }
            if let range = item.replaceRange {
                dict["startLine"] = range.start.line
                dict["startChar"] = range.start.character
                dict["endLine"] = range.end.line
                dict["endChar"] = range.end.character
            }
            return dict
        }
    }
}

/// The answer to one question about completions.
public struct EditorCompletions: Sendable, Equatable {
    public let items: [EditorCompletion]
    /// Whether to ask again after the next letter, because there are more items.
    public let isIncomplete: Bool

    public init(_ items: [EditorCompletion] = [], isIncomplete: Bool = false) {
        self.items = items
        self.isIncomplete = isIncomplete
    }

    /// A language server's answer.
    public init(answer: Any?) {
        self.init(
            EditorCompletion.list(answer), isIncomplete: (answer as? [String: Any])?["isIncomplete"] as? Bool ?? false)
    }
}

/// The characters after which the editor asks by itself.
public struct EditorTriggers: Sendable, Equatable {
    public var completion: String
    public var signature: String

    public init(completion: String = "", signature: String = "") {
        self.completion = completion
        self.signature = signature
    }

    public var bridgePayload: [String: Any] { ["completion": completion, "signature": signature] }
}

public struct EditorHover: Codable, Sendable, Equatable {
    public let contents: String
    public let range: EditorRange?

    public init(contents: String, range: EditorRange? = nil) {
        self.contents = contents
        self.range = range
    }

    /// A language server's answer. Nil if it says nothing.
    public init?(_ answer: Any?) {
        guard let answer = answer as? [String: Any] else { return nil }
        let text = markdown(answer["contents"]).trimmingCharacters(in: .whitespacesAndNewlines)
        guard !text.isEmpty else { return nil }
        self.init(contents: text, range: (answer["range"] as? [String: Any]).flatMap(EditorRange.init))
    }

    public var bridgePayload: [String: Any] {
        var dict: [String: Any] = ["contents": contents]
        if let range {
            dict["startLine"] = range.start.line
            dict["startChar"] = range.start.character
            dict["endLine"] = range.end.line
            dict["endChar"] = range.end.character
        }
        return dict
    }
}

/// Text from a language server, in any of the forms that the protocol has for it.
func markdown(_ contents: Any?) -> String {
    switch contents {
    case let text as String: text
    case let parts as [Any]: parts.map(markdown).joined(separator: "\n\n")
    case let part as [String: Any]:
        // The older form for code has a language and no kind.
        if let language = part["language"] as? String {
            "```\(language)\n\(part["value"] as? String ?? "")\n```"
        } else {
            part["value"] as? String ?? ""
        }
    default: ""
    }
}

/// The parameters of the call around the cursor.
public struct EditorSignature: Sendable, Equatable {
    public let label: String
    /// The present parameter, in UTF-16 code units of the label.
    public let parameter: Range<Int>?
    public let documentation: String

    public init(label: String, parameter: Range<Int>? = nil, documentation: String = "") {
        self.label = label
        self.parameter = parameter
        self.documentation = documentation
    }

    /// A language server's answer. Nil if the cursor isn't in a call.
    public init?(_ answer: Any?) {
        guard let answer = answer as? [String: Any], let signatures = answer["signatures"] as? [[String: Any]] else {
            return nil
        }
        let active = answer["activeSignature"] as? Int ?? 0
        guard let signature = signatures.indices.contains(active) ? signatures[active] : signatures.first,
            let label = signature["label"] as? String
        else { return nil }
        let index = signature["activeParameter"] as? Int ?? answer["activeParameter"] as? Int ?? 0
        let parameters = signature["parameters"] as? [[String: Any]] ?? []
        self.init(
            label: label,
            parameter: parameters.indices.contains(index)
                ? Self.place(parameters[...index].map { $0["label"] }, in: label) : nil,
            documentation: markdown(signature["documentation"]))
    }

    /// The place of the last parameter. Each one is a part of the label, or the place of one.
    private static func place(_ parameters: [Any?], in label: String) -> Range<Int>? {
        if let ends = parameters.last as? [Int], ends.count == 2, 0 <= ends[0], ends[0] <= ends[1] {
            return ends[0]..<ends[1]
        }
        // Two parameters can have the same text, and so can the function.
        let label = label as NSString
        var found = label.range(of: "(")
        for parameter in parameters {
            guard let name = parameter as? String else { return nil }
            let start = found.location == NSNotFound ? 0 : NSMaxRange(found)
            found = label.range(of: name, range: NSRange(location: start, length: label.length - start))
            if found.location == NSNotFound { return nil }
        }
        return Range(found)
    }

    public var bridgePayload: [String: Any] {
        var dict: [String: Any] = ["label": label, "documentation": documentation]
        if let parameter { dict["parameter"] = [parameter.lowerBound, parameter.upperBound] }
        return dict
    }
}

/// The meaning of each name in a text, as a language server knows it.
public struct EditorTokens: Sendable, Equatable {
    /// The names of the kinds, which `data` counts from zero.
    public let types: [String]
    /// Five numbers for each token, as in the protocol: lines and characters since the last one, its length,
    /// its kind and its modifiers.
    public let data: [Int]

    public init(types: [String] = [], data: [Int] = []) {
        self.types = types
        self.data = data
    }
}

/// The whole text of a function, type or module, and where it is in its file.
public struct EditorSource: Sendable, Equatable {
    public let name: String
    /// The file's name as an import finds it, such as `std/str.tin`.
    public let path: String
    /// Whether it is in the file that the question was about.
    public let inSameFile: Bool
    /// Zero-based, in the file.
    public let start: EditorPosition
    public let cursor: EditorPosition
    public let code: String

    public init(
        name: String,
        path: String,
        inSameFile: Bool = false,
        start: EditorPosition,
        cursor: EditorPosition,
        code: String
    ) {
        self.name = name
        self.path = path
        self.inSameFile = inSameFile
        self.start = start
        self.cursor = cursor
        self.code = code
    }

    /// A language server's answer. Nil if it found nothing.
    public init?(_ answer: Any?) {
        guard let result = answer as? [String: Any],
            let name = result["name"] as? String, let path = result["path"] as? String,
            let inSameFile = result["inSameFile"] as? Bool,
            let line = result["line"] as? Int, let character = result["character"] as? Int,
            let cursorLine = result["cursorLine"] as? Int,
            let cursorCharacter = result["cursorCharacter"] as? Int,
            let code = result["code"] as? String
        else { return nil }
        self.name = name
        self.path = path
        self.inSameFile = inSameFile
        self.code = code
        start = EditorPosition(line: line, character: character)
        cursor = EditorPosition(line: cursorLine, character: cursorCharacter)
    }
}
