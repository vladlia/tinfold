import EditorModels
import Foundation

/// One line match from a workspace text search.
public struct TextSearchMatch: Sendable, Equatable {
    public let path: String
    public let relative: String
    public var line: Int { range.start.line }
    public var column: Int { range.start.character }
    public let lineText: String
    public let range: EditorRange
}

/// Fast, case-insensitive substring search across workspace files and open unsaved buffers.
public enum TextSearch {
    public static let defaultLimit = 200
    public static let maxFileBytes = 1_048_576

    public static func search(
        _ query: String,
        in files: [QuickOpenFile],
        unsaved: [String: String] = [:],
        limit: Int = defaultLimit
    ) -> [TextSearchMatch] {
        guard !query.isEmpty, !query.utf8.contains(where: { $0 == 10 || $0 == 13 }), limit > 0 else { return [] }
        let ascii = query.utf8.allSatisfy { $0 < 128 } ? query.lowercased() : nil
        var results: [TextSearchMatch] = []
        results.reserveCapacity(min(limit, 64))

        for file in files {
            if Task.isCancelled || results.count >= limit { break }
            guard let text = unsaved[file.path] ?? loadText(at: file.path) else { continue }
            // Reject ASCII misses cheaply. Bound the temporary copy even for large edited buffers.
            if let ascii, text.utf8.count <= maxFileBytes, text.utf8.allSatisfy({ $0 < 128 }),
                !text.lowercased().contains(ascii) { continue }
            search(query, in: text, file: file, limit: limit, into: &results)
        }
        return results
    }

    // Skip unmatched lines without allocating strings for them. The editor counts LF and UTF-16.
    private static func search(
        _ query: String, in text: String, file: QuickOpenFile, limit: Int, into results: inout [TextSearchMatch]
    ) {
        var start = text.startIndex, line = 0
        while start < text.endIndex, !Task.isCancelled, results.count < limit,
            let hit = text.range(of: query, options: .caseInsensitive, range: start..<text.endIndex)
        {
            let prefix = text.utf8[start..<hit.lowerBound]
            line += prefix.count { $0 == 10 }
            let first = prefix.lastIndex(of: 10).map { text.utf8.index(after: $0) } ?? start
            let end = text.utf8[hit.upperBound...].firstIndex(of: 10) ?? text.endIndex
            let column = text.utf16.distance(from: first, to: hit.lowerBound)
            let range = EditorRange(
                start: EditorPosition(line: line, character: column),
                end: EditorPosition(line: line, character: column + text[hit].utf16.count))
            let last = text.utf8[first..<end].last == 13 ? text.utf8.index(before: end) : end
            let preview = String(text[first..<last].trimmingCharacters(in: .whitespaces).prefix(120))
            results.append(.init(path: file.path, relative: file.relative, lineText: preview, range: range))
            guard end < text.endIndex else { break }
            start = text.utf8.index(after: end)
            line += 1
        }
    }

    private static func loadText(at path: String) -> String? {
        guard let file = FileHandle(forReadingAtPath: path) else { return nil }
        defer { try? file.close() }
        // Check the opened target, including through symlinks, and bound reads if it grows.
        var info = stat()
        guard fstat(file.fileDescriptor, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
            info.st_size <= maxFileBytes,
            let data = try? file.read(upToCount: Int(info.st_size) + 1),
            data.count <= maxFileBytes, !data.has(0)
        else { return nil }
        let bytes = data.starts(with: [0xEF, 0xBB, 0xBF]) ? data.dropFirst(3) : data[...]
        return String(validating: bytes, as: UTF8.self)
    }
}

extension Workspace {
    /// Search the same buffer that opening a result will select, even in another window.
    public func searchFiles() async -> (files: [QuickOpenFile], unsaved: [String: String]) {
        var listed = await files(resolveLinks: true)
        let tabs = app.open.flatMap(\.tabs)
        for file in tabs where file.status == .missing { includeMissing(file.path, in: &listed) }
        guard !tabs.isEmpty, !Task.isCancelled else { return (listed, [:]) }

        // Only flush windows and copy buffers that can contribute a result.
        let paths = Set(tabs.map(\.path))
        let included = await Task.detached { [listed] in
            Set(listed.lazy.map(\.path).filter { paths.contains($0) })
        }.value
        var unsaved: [String: String] = [:]
        for owner in app.open {
            if Task.isCancelled { return ([], [:]) }
            if let selected = owner.selected, included.contains(selected.path) { await owner.flush() }
            for file in owner.tabs where file.hasUnsavedText && included.contains(file.path) {
                unsaved[file.path] = file.buffer.text
            }
        }
        return (listed, unsaved)
    }

    private func includeMissing(_ path: String, in listed: inout [QuickOpenFile]) {
        guard let tree = tree(of: path), showsIgnored || !tree.visible([path]).isEmpty,
            !listed.contains(where: { $0.path == path }) else { return }
        let prefix = trees.count > 1 ? Paths.name(tree.root) + "/" : ""
        let relative = path.dropFirst(tree.root == "/" ? 1 : tree.root.count + 1)
        listed.append(.init(path: path, relative: prefix + relative))
    }
}
