import Foundation

/// Finds the files that `.gitignore` excludes.
final class Ignore {
    private struct Rule {
        /// The names of the path, where `**` stands for any number of them.
        let names: [String]
        let isExclusion: Bool
        let foldersOnly: Bool

        init?(_ line: Substring) {
            var line = line
            while line.last == " ", line.dropLast().last != "\\" { line.removeLast() }
            guard !line.isEmpty, line.first != "#" else { return nil }
            isExclusion = line.first != "!"
            if !isExclusion { line.removeFirst() }
            foldersOnly = line.last == "/"
            if foldersOnly { line.removeLast() }
            // A slash before the end ties the rule to its folder.
            let isAnchored = line.contains("/")
            if line.first == "/" { line.removeFirst() }
            guard !line.isEmpty else { return nil }
            names = (isAnchored ? [] : ["**"]) + line.split(separator: "/").map(String.init)
        }

        func matches(_ path: ArraySlice<Substring>, isFolder: Bool) -> Bool {
            (isFolder || !foldersOnly) && Self.match(names[...], path)
        }

        private static func match(_ names: ArraySlice<String>, _ path: ArraySlice<Substring>) -> Bool {
            guard let name = names.first else { return path.isEmpty }
            if name == "**" {
                // At the end, it matches only what is inside the folder.
                if names.count == 1 { return !path.isEmpty }
                return path.indices.contains { match(names.dropFirst(), path[$0...]) }
            }
            guard let first = path.first, fnmatch(name, String(first), 0) == 0 else { return false }
            return match(names.dropFirst(), path.dropFirst())
        }
    }

    /// The root and the folders around it, up to the one of the repository. The last one is the root.
    private let base: [String]
    private var rules: [String: [Rule]] = [:]

    init(root: String) {
        var folders = [root], folder = root
        let files = FileManager.default
        while !files.fileExists(atPath: Paths.join(folder, ".git")), folder != "/" {
            folder = Paths.parent(folder)
            folders.insert(folder, at: 0)
        }
        // Without a repository, only the files in the root count.
        base = files.fileExists(atPath: Paths.join(folder, ".git")) ? folders : [root]
    }

    /// Forgets the rules, after a change to a `.gitignore`.
    func reset() { rules = [:] }

    /// Doesn't look at the folders around `path`. Everything in an ignored folder is ignored too.
    func excludes(_ path: String, isFolder: Bool) -> Bool {
        guard let top = base.first, Paths.contains(top, path), path != top else { return false }
        let names = path.dropFirst(top == "/" ? 1 : top.count + 1).split(separator: "/")
        // The closest file wins, and in it the last rule.
        for depth in names.indices.reversed() {
            let folder = names[..<depth].reduce(top) { Paths.join($0, String($1)) }
            if let rule = rules(in: folder).last(where: { $0.matches(names[depth...], isFolder: isFolder) }) {
                return rule.isExclusion
            }
        }
        return false
    }

    private func rules(in folder: String) -> [Rule] {
        if let known = rules[folder] { return known }
        let text = (try? String(contentsOfFile: Paths.join(folder, ".gitignore"), encoding: .utf8)) ?? ""
        let found = text.split(whereSeparator: \.isNewline).compactMap(Rule.init)
        rules[folder] = found
        return found
    }
}
