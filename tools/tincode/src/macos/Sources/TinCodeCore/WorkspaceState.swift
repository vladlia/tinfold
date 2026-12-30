import EditorModels
import Foundation

/// What the app remembers about a workspace. It stays in Application Support.
public struct WorkspaceState: Codable, Equatable, Sendable {
    struct Tab: Codable, Equatable {
        var path: String
        var cursor = 0
        var scroll = 0.0
    }

    public internal(set) var roots: [String] = []
    /// The `.tincode-workspace` file, if there is one.
    public internal(set) var file: String?
    var tabs: [Tab] = []
    var selected: String?
    var preview: String?
    var expanded: [String] = []
    /// The window's frame, as AppKit writes it.
    public var frame: String?
    /// The width of the file panel in points.
    public var sidebarWidth: Double?
    /// Saved run target for this workspace (never auto-executed on restore).
    public var runConfiguration: RunConfiguration?

    /// Whether both are about the same folders.
    func isSame(as other: WorkspaceState) -> Bool { file == other.file && Set(roots) == Set(other.roots) }

    public var title: String {
        if let file { return ((file as NSString).lastPathComponent as NSString).deletingPathExtension }
        return roots.map(Paths.name).joined(separator: ", ")
    }
}

/// All windows of the last run, and the workspaces used before.
struct SavedState: Codable {
    var open: [WorkspaceState] = []
    var recent: [WorkspaceState] = []
}

/// A `.tincode-workspace` file. Keeps entries that this version doesn't know.
struct WorkspaceFile {
    static let ending = "tincode-workspace"

    let path: String
    private var entries: [String: Any] = [:]

    init(path: String) { self.path = path }

    init(reading path: String) throws {
        self.path = path
        let data = try Data(contentsOf: URL(fileURLWithPath: path))
        guard let entries = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            entries["folders"] is [String]
        else { throw Problem("\(Paths.name(path)) isn't a workspace file. It needs a list named \"folders\".") }
        self.entries = entries
    }

    /// The folders as roots. One that is gone stays in the list.
    func roots() throws -> [String] {
        var roots: [String] = []
        for folder in folders.map({ Paths.canonical($0) ?? $0 }) where !roots.contains(folder) {
            try Paths.checkOverlap(of: folder, with: roots)
            roots.append(folder)
        }
        return roots
    }

    private var folders: [String] {
        (entries["folders"] as? [String] ?? []).map {
            $0.hasPrefix("/")
                ? $0 : URL(fileURLWithPath: $0, relativeTo: URL(fileURLWithPath: Paths.parent(path) + "/")).standardizedFileURL.path
        }
    }

    func languages() throws -> [String: LanguageTable.Entry] {
        try entries["languages"].map { try LanguageTable.entries($0, in: path) } ?? [:]
    }

    mutating func write(folders: [String]) throws {
        entries["folders"] = folders.map(relative)
        if entries["languages"] == nil { entries["languages"] = [String: Any]() }
        let options: JSONSerialization.WritingOptions = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        try JSONSerialization.data(withJSONObject: entries, options: options)
            .write(to: URL(fileURLWithPath: path), options: .atomic)
    }

    private func relative(_ folder: String) -> String {
        let here = (Paths.parent(path) as NSString).pathComponents, there = (folder as NSString).pathComponents
        let shared = zip(here, there).prefix { $0 == $1 }.count
        // Only the disk itself is shared, so the two aren't related.
        guard shared > 1 else { return folder }
        let names = Array(repeating: "..", count: here.count - shared) + there[shared...]
        return names.isEmpty ? "." : names.joined(separator: "/")
    }
}
