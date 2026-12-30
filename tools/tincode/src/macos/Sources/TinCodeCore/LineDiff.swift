import EditorModels
import Foundation

/// Pure `nonisolated` Myers line diff for live editor gutter markers and inline Revert Hunk.
public enum LineDiff {
    public static let maxLiveDiffBytes = 2 * 1024 * 1024
    public static let maxEditDistance = 512

    public struct TextMetadata: Equatable, Sendable {
        public let normalized: String
        public let hasBOM: Bool
        public let usesCRLF: Bool
        public let hasMixedLineEndings: Bool
        public let hasTrailingNewline: Bool
    }

    /// Normalizes text identically to `TextFile.swift` (strips UTF-8 BOM, normalizes consistent CRLF to LF).
    public static func normalize(_ raw: String) -> TextMetadata {
        var text = raw
        let hasBOM = text.hasPrefix("\u{FEFF}")
        if hasBOM { text.removeFirst() }
        let hasCRLF = text.contains("\r\n")
        let stripped = hasCRLF ? text.replacingOccurrences(of: "\r\n", with: "") : text
        let hasBareLF = stripped.contains("\n")
        let hasBareCR = stripped.contains("\r")
        let mixed = (hasCRLF && (hasBareLF || hasBareCR)) || hasBareCR
        let normalized = (hasCRLF && !mixed) ? text.replacingOccurrences(of: "\r\n", with: "\n") : text
        return TextMetadata(
            normalized: normalized,
            hasBOM: hasBOM,
            usesCRLF: hasCRLF && !mixed,
            hasMixedLineEndings: mixed,
            hasTrailingNewline: normalized.hasSuffix("\n"))
    }

    /// Computes contiguous `GitHunk`s between `oldText` and `newText`.
    /// Returns `nil` when either input exceeds `maxLiveDiffBytes` or Myers edit distance exceeds `maxEditDistance`.
    public static func diff(old oldText: String, new newText: String) -> [GitHunk]? {
        if oldText.utf8.count > maxLiveDiffBytes || newText.utf8.count > maxLiveDiffBytes { return nil }
        if oldText == newText { return [] }

        let oldMeta = normalize(oldText)
        let newMeta = normalize(newText)
        if oldMeta.normalized == newMeta.normalized { return [] }

        let stripTrailing = oldMeta.hasTrailingNewline == newMeta.hasTrailingNewline
        let a = splitLines(oldMeta.normalized, stripTrailingEmpty: stripTrailing)
        let b = splitLines(newMeta.normalized, stripTrailingEmpty: stripTrailing)
        guard let ops = myers(a, b, maxD: maxEditDistance) else { return nil }

        return groupHunks(ops: ops, a: a, b: b, oldEndedWithNewline: oldMeta.hasTrailingNewline)
    }

    private static func splitLines(_ text: String, stripTrailingEmpty: Bool) -> [String] {
        if text.isEmpty { return [] }
        var lines = text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        if stripTrailingEmpty, text.hasSuffix("\n"), lines.last == "" { lines.removeLast() }
        return lines
    }

    private enum Op {
        case equal(Int, Int)
        case delete(Int)
        case insert(Int)
    }

    /// Standard Myers O((N+M)D) shortest edit script with step cap.
    private static func myers(_ a: [String], _ b: [String], maxD: Int) -> [Op]? {
        let n = a.count, m = b.count
        if n == 0 { return (0..<m).map(Op.insert) }
        if m == 0 { return (0..<n).map(Op.delete) }

        let limit = min(n + m, maxD)
        let offset = limit
        var v = Array(repeating: 0, count: 2 * limit + 1)
        // Store only the active [-d..d] window per step (O(D^2) total ints, <= 2 MiB at D=512).
        var trace: [[Int]] = []
        trace.reserveCapacity(min(limit + 1, 64))

        for d in 0...limit {
            if d & 15 == 0, Task.isCancelled { return nil }
            let lo = offset - d
            let hi = offset + d
            trace.append(Array(v[lo...hi]))
            var k = -d
            while k <= d {
                let idx = k + offset
                var x: Int
                if k == -d || (k != d && v[idx - 1] < v[idx + 1]) {
                    x = v[idx + 1]
                } else {
                    x = v[idx - 1] + 1
                }
                var y = x - k
                while x < n && y < m && a[x] == b[y] {
                    x += 1
                    y += 1
                }
                v[idx] = x
                if x >= n && y >= m {
                    return backtrack(trace: trace, a: a, b: b, d: d)
                }
                k += 2
            }
        }
        return nil
    }

    private static func backtrack(trace: [[Int]], a: [String], b: [String], d finalD: Int) -> [Op] {
        var ops: [Op] = []
        var x = a.count, y = b.count
        for d in stride(from: finalD, through: 1, by: -1) {
            let v = trace[d] // indexed by k + d
            let k = x - y
            let idx = k + d
            let prevK: Int
            if k == -d || (k != d && v[idx - 1] < v[idx + 1]) {
                prevK = k + 1
            } else {
                prevK = k - 1
            }
            let prevX = v[prevK + d]
            let prevY = prevX - prevK

            while x > prevX && y > prevY {
                ops.append(.equal(x - 1, y - 1))
                x -= 1
                y -= 1
            }
            if x == prevX {
                ops.append(.insert(y - 1))
                y -= 1
            } else {
                ops.append(.delete(x - 1))
                x -= 1
            }
        }
        while x > 0 && y > 0 {
            ops.append(.equal(x - 1, y - 1))
            x -= 1
            y -= 1
        }
        return ops.reversed()
    }

    private static func groupHunks(ops: [Op], a: [String], b: [String], oldEndedWithNewline: Bool) -> [GitHunk] {
        var hunks: [GitHunk] = []
        var i = 0
        var oldPos = 0
        var newPos = 0

        while i < ops.count {
            if case .equal = ops[i] {
                oldPos += 1
                newPos += 1
                i += 1
                continue
            }
            let startOld = oldPos
            let startNew = newPos
            var oldLines: [String] = []
            var newLines: [String] = []

            while i < ops.count {
                switch ops[i] {
                case .equal:
                    break
                case .delete(let ai):
                    oldLines.append(a[ai])
                    oldPos += 1
                    i += 1
                    continue
                case .insert(let bi):
                    newLines.append(b[bi])
                    newPos += 1
                    i += 1
                    continue
                }
                break
            }

            let kind: GitHunk.Kind
            if oldLines.isEmpty {
                kind = .added
            } else if newLines.isEmpty {
                kind = .deleted
            } else {
                kind = .modified
            }
            let oldStart1 = oldLines.isEmpty ? startOld : startOld + 1
            let newStart1 = newLines.isEmpty ? startNew : startNew + 1
            let id = "\(oldStart1),\(oldLines.count):\(newStart1),\(newLines.count)"
            hunks.append(GitHunk(
                id: id, kind: kind,
                oldStart: oldStart1, oldCount: oldLines.count,
                newStart: newStart1, newCount: newLines.count,
                oldLines: oldLines, newLines: newLines,
                oldEndedWithNewline: oldEndedWithNewline))
        }
        return hunks
    }
}
