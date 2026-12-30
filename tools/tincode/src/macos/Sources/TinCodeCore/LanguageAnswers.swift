import EditorModels
import Foundation

/// A part of a file, such as a definition.
public struct FileLocation: Sendable, Equatable {
    public let path: String
    public let range: EditorRange

    /// The locations of a language server's answer. It can be one, a list, or a list of links.
    static func list(_ answer: Any?) -> [FileLocation] {
        (answer as? [[String: Any]] ?? (answer as? [String: Any]).map { [$0] } ?? []).compactMap(Self.init)
    }

    public init(path: String, range: EditorRange) {
        self.path = path
        self.range = range
    }

    fileprivate init?(_ item: [String: Any]) {
        let range = item["targetSelectionRange"] ?? item["range"]
        guard let path = (item["targetUri"] ?? item["uri"]).flatMap(Paths.path),
            let range = (range as? [String: Any]).flatMap(EditorRange.init)
        else { return nil }
        self.init(path: path, range: range)
    }
}

/// A declaration, as a language server lists it.
public struct CodeSymbol: Sendable {
    public let name: String
    /// Numbered as in the protocol for language servers.
    public let kind: Int
    /// What it is a part of, or an empty text.
    public let container: String
    /// How many symbols of its list are around it.
    public let depth: Int
    /// The place of the whole declaration.
    public let whole: FileLocation
    /// The place of its name.
    public let start: EditorPosition

    /// The symbols of a language server's answer about `file`, from the top to the end, or about all files, with
    /// the best match first.
    static func list(_ answer: Any?, in file: String? = nil) -> [CodeSymbol] {
        var symbols: [CodeSymbol] = []
        func add(_ items: Any?, _ container: String, _ depth: Int) {
            var found = (items as? [[String: Any]] ?? []).compactMap { item in
                CodeSymbol(item, file, container, depth).map { (item: item, symbol: $0) }
            }
            if file != nil { found.sort { $0.symbol.start < $1.symbol.start } }
            for (item, symbol) in found {
                symbols.append(symbol)
                add(item["children"], symbol.name, depth + 1)
            }
        }
        add(answer, "", 0)
        return symbols
    }

    private init?(_ item: [String: Any], _ file: String?, _ container: String, _ depth: Int) {
        guard let name = item["name"] as? String else { return nil }
        if let range = (item["range"] as? [String: Any]).flatMap(EditorRange.init), let file {
            whole = FileLocation(path: file, range: range)
            start = (item["selectionRange"] as? [String: Any]).flatMap(EditorRange.init)?.start ?? range.start
        } else if let location = (item["location"] as? [String: Any]).flatMap(FileLocation.init) {
            // The older form, and the one for all files.
            whole = location
            start = location.range.start
        } else {
            return nil
        }
        self.name = name
        kind = item["kind"] as? Int ?? 0
        self.container = item["containerName"] as? String ?? container
        self.depth = depth
    }
}

/// Changes that a language server wants in any number of files.
struct WorkspaceEdit {
    private(set) var files: [String: [EditorEdit]] = [:]
    /// The versions of open files that the edits are for, if the server says so.
    private(set) var versions: [String: Int] = [:]

    /// Fails if any part of it is broken or can't be done, because the parts belong together.
    init(_ answer: Any?) throws {
        // No answer means that there is nothing to change.
        guard let answer = answer as? [String: Any] else { return }
        if let changes = answer["documentChanges"] as? [[String: Any]] {
            for change in changes {
                if change["kind"] != nil { throw Problem("The language server wants to create, move or delete files.") }
                let document = change["textDocument"] as? [String: Any]
                try add(change["edits"], to: document?["uri"], version: document?["version"] as? Int)
            }
        } else {
            for (uri, edits) in answer["changes"] as? [String: Any] ?? [:] { try add(edits, to: uri) }
        }
    }

    private mutating func add(_ edits: Any?, to uri: Any?, version: Int? = nil) throws {
        guard let path = uri.flatMap(Paths.path), let edits = EditorEdit.list(edits) else {
            throw Problem("TinCode doesn't understand the edits of the language server.")
        }
        if edits.isEmpty { return }
        guard let path = Paths.canonical(path) else { throw Problem("There is no file \(path).") }
        files[path, default: []] += edits
        if let version { versions[path] = version }
    }
}

/// Something that a language server can do about the code at the cursor.
public struct CodeAction {
    public let title: String
    /// Whether it is the best answer to a problem.
    public let isPreferred: Bool
    /// The server's own form, to ask for an edit that it hasn't made yet.
    let item: [String: Any]
    var hasEdit: Bool { Self.has("edit", item) }

    /// Whether a part of the protocol's form is there. Some servers write null for one that isn't.
    static func has(_ part: String, _ item: [String: Any]) -> Bool { item[part].map { !($0 is NSNull) } ?? false }

    /// Only actions that do nothing but edit files, the best ones first. `resolves` says that the server can make
    /// edits later.
    static func list(_ answer: Any?, resolves: Bool) -> [CodeAction] {
        let actions = (answer as? [[String: Any]] ?? []).compactMap { item -> CodeAction? in
            guard let title = item["title"] as? String, !has("disabled", item), !has("command", item),
                has("edit", item) || resolves
            else { return nil }
            return CodeAction(title: title, isPreferred: item["isPreferred"] as? Bool ?? false, item: item)
        }
        return actions.filter(\.isPreferred) + actions.filter { !$0.isPreferred }
    }
}
