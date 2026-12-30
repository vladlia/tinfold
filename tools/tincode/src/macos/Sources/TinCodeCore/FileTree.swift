import Foundation

/// The files of one root. Reads a folder when it is first expanded.
@MainActor @Observable public final class FileTree: Identifiable {
    public struct Row: Identifiable, Equatable {
        public let path: String
        public let depth: Int
        public let isFolder: Bool
        public let isExpanded: Bool
        public let isIgnored: Bool
        public var id: String { path }
        public var name: String { Paths.name(path) }
    }

    private struct Entry {
        let path: String
        let isFolder: Bool
        /// Matching the rules is slow, so the answer stays until a rule or the folder changes.
        let isIgnored: Bool
    }

    public nonisolated let root: String
    /// The visible rows. The first one is the root.
    public private(set) var rows: [Row] = []
    public private(set) var isMissing = false
    public private(set) var expanded: Set<String>
    var showsIgnored: Bool { didSet { if showsIgnored != oldValue { layOut() } } }

    @ObservationIgnored private var folders: [String: [Entry]] = [:]
    @ObservationIgnored private let ignore: Ignore

    /// Never shown, not even with the ignored files.
    nonisolated static let hidden: Set = [".git", ".DS_Store"]

    init(root: String, expanded: Set<String>? = nil, showsIgnored: Bool) {
        self.root = root
        self.expanded = expanded ?? [root]
        self.showsIgnored = showsIgnored
        ignore = Ignore(root: root)
        layOut()
    }

    public func setExpanded(_ path: String, _ isExpanded: Bool) {
        if isExpanded { expanded.insert(path) } else { expanded.remove(path) }
        layOut()
    }

    /// Expands the folders around a file.
    public func reveal(_ path: String) {
        var child = path
        var folder = Paths.parent(path)
        while Paths.contains(root, folder) {
            expanded.insert(folder)
            if let cached = folders[folder], !cached.contains(where: { $0.path == child }),
                FileManager.default.fileExists(atPath: child)
            {
                folders[folder] = nil
            }
            child = folder
            folder = Paths.parent(folder)
            if folder == "/" { break }
        }
        layOut()
    }

    /// Reads the folders around the changed paths again. Nil means that anything can have changed.
    func update(_ changed: [String]?) {
        guard let changed else {
            folders = [:]
            ignore.reset()
            return layOut()
        }
        var isAffected = false
        for path in changed where Paths.contains(root, path) {
            let isRule = Paths.name(path) == ".gitignore"
            if isRule {
                ignore.reset()
                folders = [:]
            }
            // A folder that nobody has expanded isn't on screen.
            let hadParent = forget(Paths.parent(path)), hadFolder = forget(path)
            if hadFolder { folders = folders.filter { !Paths.contains(path, $0.key) } }
            if hadParent || hadFolder || isRule || path == root { isAffected = true }
        }
        if isAffected { layOut() }
    }

    /// The paths in this root that no rule excludes.
    func visible(_ paths: [String]) -> [String] {
        // Many files of a build share their folder.
        var known = [root: false]
        func isIgnored(_ path: String, isFolder: Bool) -> Bool {
            if let answer = known[path] { return answer }
            let answer =
                Self.hidden.contains(Paths.name(path)) || isIgnored(Paths.parent(path), isFolder: true)
                || ignore.excludes(path, isFolder: isFolder)
            if isFolder { known[path] = answer }
            return answer
        }
        return paths.filter { $0 != root && Paths.contains(root, $0) && !isIgnored($0, isFolder: false) }
    }

    /// Returns whether the folder had been read.
    private func forget(_ folder: String) -> Bool { folders.removeValue(forKey: folder) != nil }

    func move(_ old: String, to new: String) {
        expanded = Set(expanded.map { Paths.moved($0, from: old, to: new) ?? $0 })
        folders = folders.filter { !Paths.contains(old, $0.key) }
        update([old, new])
    }

    private func layOut() {
        var isFolder: ObjCBool = false
        isMissing = !(FileManager.default.fileExists(atPath: root, isDirectory: &isFolder) && isFolder.boolValue)
        var rows = [
            Row(path: root, depth: 0, isFolder: true, isExpanded: expanded.contains(root), isIgnored: false)
        ]
        if !isMissing, expanded.contains(root) { add(root, depth: 1, isIgnored: false, to: &rows) }
        if rows != self.rows { self.rows = rows }
    }

    private func add(_ folder: String, depth: Int, isIgnored: Bool, to rows: inout [Row]) {
        for entry in entries(of: folder) {
            let ignored = isIgnored || entry.isIgnored
            guard showsIgnored || !ignored else { continue }
            let isExpanded = entry.isFolder && expanded.contains(entry.path)
            rows.append(
                Row(
                    path: entry.path, depth: depth, isFolder: entry.isFolder, isExpanded: isExpanded,
                    isIgnored: ignored))
            if isExpanded { add(entry.path, depth: depth + 1, isIgnored: ignored, to: &rows) }
        }
    }

    private func entries(of folder: String) -> [Entry] {
        if let known = folders[folder] { return known }
        let names = (try? FileManager.default.contentsOfDirectory(atPath: folder)) ?? []
        let entries = names.filter { !Self.hidden.contains($0) }.map { name in
            let path = Paths.join(folder, name)
            var isFolder: ObjCBool = false
            FileManager.default.fileExists(atPath: path, isDirectory: &isFolder)
            return Entry(
                path: path, isFolder: isFolder.boolValue,
                isIgnored: ignore.excludes(path, isFolder: isFolder.boolValue))
        }.sorted {
            $0.isFolder == $1.isFolder
                ? Paths.name($0.path).localizedStandardCompare(Paths.name($1.path)) == .orderedAscending : $0.isFolder
        }
        folders[folder] = entries
        return entries
    }
}
