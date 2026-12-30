import Foundation

/// A file found in a workspace root for Quick Open.
public struct QuickOpenFile: Sendable, Equatable {
    public let path: String
    /// Relative path from the root, prefixed with the root's name when a workspace has several roots.
    public let relative: String
    public let name: String
    /// Directory portion of `relative`, or empty when at the top of a single root.
    public let folder: String

    public init(path: String, relative: String) {
        self.path = path
        self.relative = relative
        if let slash = relative.lastIndex(of: "/") {
            name = String(relative[relative.index(after: slash)...])
            folder = String(relative[..<slash])
        } else {
            name = relative
            folder = ""
        }
    }
}

/// Lists and fuzzy-matches files across workspace roots, respecting `.gitignore`.
public enum FileFinder {
    /// Walks all roots and returns non-hidden files, skipping ignored folders when `showsIgnored` is false.
    public static func list(roots: [String], showsIgnored: Bool, resolveLinks: Bool = false) -> [QuickOpenFile] {
        let multiple = roots.count > 1
        var results: [QuickOpenFile] = []
        for root in roots {
            if Task.isCancelled { return [] }
            let ignore = showsIgnored ? nil : Ignore(root: root)
            let basePrefix = multiple ? Paths.name(root) : ""
            walk(root: root, basePrefix: basePrefix, ignore: ignore, resolveLinks: resolveLinks, into: &results)
        }
        if Task.isCancelled { return [] }
        results.sort { $0.relative.localizedStandardCompare($1.relative) == .orderedAscending }
        return results
    }

    private static func walk(
        root: String, basePrefix: String, ignore: Ignore?, resolveLinks: Bool, into results: inout [QuickOpenFile]
    ) {
        var stack: [(folder: String, prefix: String)] = [(root, basePrefix)]
        while let current = stack.popLast() {
            if Task.isCancelled { return }
            guard let dir = opendir(current.folder) else { continue }
            defer { closedir(dir) }
            while let entry = readdir(dir) {
                let name = withUnsafePointer(to: entry.pointee.d_name) {
                    $0.withMemoryRebound(to: CChar.self, capacity: Int(MAXNAMLEN) + 1) { String(cString: $0) }
                }
                if name == "." || name == ".." || FileTree.hidden.contains(name) { continue }
                let path = Paths.join(current.folder, name)
                let kind = classify(path: path, type: Int32(entry.pointee.d_type))
                guard kind != .other else { continue }
                let isFolder = kind == .folder
                if let ignore, ignore.excludes(path, isFolder: isFolder) { continue }
                let relative = current.prefix.isEmpty ? name : current.prefix + "/" + name
                if isFolder {
                    stack.append((path, relative))
                } else {
                    let link = resolveLinks && Int32(entry.pointee.d_type) == DT_LNK
                    let target = link ? Paths.canonical(path) ?? path : path
                    results.append(QuickOpenFile(path: target, relative: relative))
                }
            }
        }
    }

    private enum EntryKind { case file, folder, other }

    private static func classify(path: String, type: Int32) -> EntryKind {
        switch type {
        case DT_REG: return .file
        case DT_DIR: return .folder
        case DT_LNK:
            var st = stat()
            return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG ? .file : .other
        default:
            var st = stat()
            guard lstat(path, &st) == 0 else { return .other }
            switch st.st_mode & S_IFMT {
            case S_IFREG: return .file
            case S_IFDIR: return .folder
            default: return .other
            }
        }
    }

    /// Ranks files against a query. Empty queries show open files first.
    public static func match(
        _ rawQuery: String, in files: [QuickOpenFile], openPaths: [String] = [], limit: Int = 100
    ) -> [QuickOpenFile] {
        guard limit > 0, !files.isEmpty else { return [] }
        let queryBytes = Array(rawQuery.utf8.compactMap { byte -> UInt8? in
            if byte == 0x20 || byte == 0x09 || byte == 0x0A || byte == 0x0D { return nil }
            return lower(byte)
        })
        if queryBytes.isEmpty {
            return defaultList(files: files, openPaths: openPaths, limit: limit)
        }
        let hasSlash = queryBytes.contains(0x2F)  // '/'
        let openSet = Set(openPaths)
        var best: [(score: Int, file: QuickOpenFile)] = []
        best.reserveCapacity(limit + 1)
        func comesBefore(_ a: (score: Int, file: QuickOpenFile), _ b: (score: Int, file: QuickOpenFile)) -> Bool {
            if a.score != b.score { return a.score > b.score }
            if a.file.relative.utf8.count != b.file.relative.utf8.count {
                return a.file.relative.utf8.count < b.file.relative.utf8.count
            }
            return a.file.relative < b.file.relative
        }
        var checked = 0
        for file in files {
            checked += 1
            if checked & 0x3FF == 0, Task.isCancelled { return [] }
            guard let s = score(queryBytes, hasSlash: hasSlash, file: file, isOpen: openSet.contains(file.path))
            else { continue }
            let entry = (s, file)
            if best.count == limit, let worst = best.last, !comesBefore(entry, worst) { continue }
            // Binary insert keeps memory strictly bounded to `limit`.
            var lo = 0, hi = best.count
            while lo < hi {
                let mid = (lo + hi) >> 1
                if comesBefore(entry, best[mid]) { hi = mid } else { lo = mid + 1 }
            }
            best.insert(entry, at: lo)
            if best.count > limit { best.removeLast() }
        }
        return best.map(\.file)
    }

    private static func defaultList(
        files: [QuickOpenFile], openPaths: [String], limit: Int
    ) -> [QuickOpenFile] {
        if openPaths.isEmpty { return Array(files.prefix(limit)) }
        var openOrder: [String: Int] = [:]
        openOrder.reserveCapacity(openPaths.count)
        for path in openPaths where openOrder[path] == nil {
            openOrder[path] = openOrder.count
        }
        var openMatched: [QuickOpenFile?] = Array(repeating: nil, count: openOrder.count)
        var fallback: [QuickOpenFile] = []
        fallback.reserveCapacity(limit)
        var checked = 0
        for file in files {
            checked += 1
            if checked & 0x3FF == 0, Task.isCancelled { return [] }
            if let slot = openOrder[file.path] {
                openMatched[slot] = file
            } else if fallback.count < limit {
                fallback.append(file)
            }
        }
        var result: [QuickOpenFile] = []
        result.reserveCapacity(min(files.count, limit))
        for file in openMatched.compactMap({ $0 }) {
            if result.count == limit { return result }
            result.append(file)
        }
        for file in fallback {
            if result.count == limit { break }
            result.append(file)
        }
        return result
    }

    private static func score(
        _ query: [UInt8], hasSlash: Bool, file: QuickOpenFile, isOpen: Bool
    ) -> Int? {
        let openBonus = isOpen ? 10 : 0
        if !hasSlash, let nameScore = subsequenceScore(query, in: file.name) {
            return nameScore + 1000 + openBonus
        }
        if let pathScore = subsequenceScore(query, in: file.relative) {
            return pathScore + openBonus
        }
        return nil
    }

    private static func subsequenceScore(_ query: [UInt8], in text: String) -> Int? {
        var value: Int?
        var copy = text
        copy.withUTF8 { bytes in
            let n = bytes.count, m = query.count
            guard m <= n else { return }
            var qi = 0
            var score = 0
            var prevMatch = -1
            var firstMatch = -1
            for i in 0..<n {
                let raw = bytes[i]
                if lower(raw) == query[qi] {
                    if firstMatch == -1 { firstMatch = i }
                    if prevMatch >= 0 {
                        if i == prevMatch + 1 {
                            score += 15
                        } else {
                            score -= min(i - prevMatch - 1, 12)
                        }
                    }
                    if i == 0 {
                        score += 20
                    } else {
                        let prev = bytes[i - 1]
                        if isSeparator(prev) {
                            score += 18
                        } else if isUpper(raw), isLower(prev) {
                            score += 16
                        }
                    }
                    prevMatch = i
                    qi += 1
                    if qi == m { break }
                }
            }
            guard qi == m else { return }
            if m == n { score += 500 }
            if firstMatch == 0 { score += 200 }
            score -= firstMatch
            value = score
        }
        return value
    }

    @inline(__always) private static func lower(_ b: UInt8) -> UInt8 {
        b >= 0x41 && b <= 0x5A ? b + 32 : b
    }

    @inline(__always) private static func isUpper(_ b: UInt8) -> Bool {
        b >= 0x41 && b <= 0x5A
    }

    @inline(__always) private static func isLower(_ b: UInt8) -> Bool {
        b >= 0x61 && b <= 0x7A
    }

    @inline(__always) private static func isSeparator(_ b: UInt8) -> Bool {
        b == 0x2F || b == 0x2E || b == 0x2D || b == 0x5F || b == 0x20
    }
}

extension Workspace {
    /// Lists files across all roots on a background thread, propagating cancellation.
    public func files(resolveLinks: Bool = false) async -> [QuickOpenFile] {
        let roots = self.roots, showsIgnored = self.showsIgnored
        let worker = Task.detached { FileFinder.list(roots: roots, showsIgnored: showsIgnored, resolveLinks: resolveLinks) }
        return await withTaskCancellationHandler {
            await worker.value
        } onCancel: {
            worker.cancel()
        }
    }
}
