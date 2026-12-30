import EditorModels
import Foundation

/// Places in one file, with the lines that they are on.
public struct FileMatches: Identifiable, Sendable {
    public struct Match: Sendable {
        public let range: EditorRange
        /// The text of the first line, without its indentation.
        public let line: String
    }

    public let path: String
    public let matches: [Match]
    public var id: String { path }

    init(path: String, text: String, ranges: [EditorRange]) {
        let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
        self.path = path
        matches = ranges.sorted { $0.start < $1.start }.map { range in
            let line = lines.indices.contains(range.start.line) ? lines[range.start.line] : ""
            // A line can be a whole file, such as in packed code.
            return Match(range: range, line: line.prefix(500).trimmingCharacters(in: .whitespaces))
        }
    }
}

extension Workspace {
    /// Groups places by file and reads their lines. A file that can't be read has empty lines.
    public func matches(of locations: [FileLocation]) async -> [FileMatches] {
        let places = Dictionary(grouping: locations, by: \.path)
        let texts = Dictionary(uniqueKeysWithValues: tabs.map { ($0.path, $0.buffer) }).filter { places[$0.key] != nil }
            .mapValues(\.text)
        return await Task.detached {
            places.map { path, locations in
                let text = texts[path] ?? (try? TextFile(path: path).text) ?? ""
                return FileMatches(path: path, text: text, ranges: locations.map(\.range))
            }.sorted { $0.path < $1.path }
        }.value
    }
}
