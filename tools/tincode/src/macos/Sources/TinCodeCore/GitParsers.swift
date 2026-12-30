import Foundation

/// Pure `nonisolated` parsers for Git porcelain v2, branches, worktrees, commit logs, and `-U3` diffs.
public enum GitParsers {
    public struct StatusResult: Sendable, Equatable {
        public let head: GitHead
        public let headOID: String?
        public let files: [String: GitFileStatus]
    }

    /// Parses `git status --porcelain=v2 -z --branch --untracked-files=all`.
    public static func parsePorcelainV2(_ data: Data) -> StatusResult {
        let records = splitNUL(data)
        var headOID: String?
        var headName: String?
        var files: [String: GitFileStatus] = [:]

        var i = 0
        while i < records.count {
            let rec = records[i]
            i += 1
            if rec.isEmpty { continue }

            if rec.hasPrefix("# branch.oid ") {
                let oid = String(rec.dropFirst("# branch.oid ".count))
                headOID = oid == "(initial)" ? nil : oid
            } else if rec.hasPrefix("# branch.head ") {
                headName = String(rec.dropFirst("# branch.head ".count))
            } else if rec.hasPrefix("1 ") {
                // 1 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <path>
                let parts = rec.split(separator: " ", maxSplits: 8, omittingEmptySubsequences: false)
                guard parts.count == 9 else { continue }
                let xy = Array(parts[1])
                let sub = String(parts[2])
                let path = String(parts[8])
                let staged = parseXY(xy.first)
                let unstaged = parseXY(xy.count > 1 ? xy[1] : nil)
                let (isSub, subSum) = parseSubmodule(sub)
                let isIntent = xy.count == 2 && xy[0] == "." && xy[1] == "A"
                files[path] = GitFileStatus(
                    repoPath: path, staged: staged, unstaged: unstaged,
                    originalRepoPath: nil, isSubmodule: isSub, submoduleSummary: subSum,
                    isIntentToAdd: isIntent)
            } else if rec.hasPrefix("2 ") {
                // 2 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <X><score> <path>\0<origPath>\0
                let parts = rec.split(separator: " ", maxSplits: 9, omittingEmptySubsequences: false)
                guard parts.count == 10 else { continue }
                let origPath = i < records.count ? records[i] : nil
                if origPath != nil { i += 1 }
                let xy = Array(parts[1])
                let sub = String(parts[2])
                let path = String(parts[9])
                let staged = parseXY(xy.first)
                let unstaged = parseXY(xy.count > 1 ? xy[1] : nil)
                let (isSub, subSum) = parseSubmodule(sub)
                files[path] = GitFileStatus(
                    repoPath: path, staged: staged, unstaged: unstaged,
                    originalRepoPath: origPath, isSubmodule: isSub, submoduleSummary: subSum,
                    isIntentToAdd: false)
            } else if rec.hasPrefix("u ") {
                // u <XY> <sub> <m1> <m2> <m3> <mW> <h1> <h2> <h3> <path>
                let parts = rec.split(separator: " ", maxSplits: 10, omittingEmptySubsequences: false)
                guard parts.count == 11 else { continue }
                let sub = String(parts[2])
                let path = String(parts[10])
                let (isSub, subSum) = parseSubmodule(sub)
                files[path] = GitFileStatus(
                    repoPath: path, staged: .conflicted, unstaged: .conflicted,
                    originalRepoPath: nil, isSubmodule: isSub, submoduleSummary: subSum,
                    isIntentToAdd: false)
            } else if rec.hasPrefix("? ") {
                let path = String(rec.dropFirst(2))
                if let existing = files[path], existing.staged != nil {
                    files[path] = GitFileStatus(
                        repoPath: path, staged: existing.staged, unstaged: .untracked,
                        originalRepoPath: existing.originalRepoPath, isSubmodule: existing.isSubmodule,
                        submoduleSummary: existing.submoduleSummary, isIntentToAdd: existing.isIntentToAdd)
                } else {
                    files[path] = GitFileStatus(repoPath: path, staged: nil, unstaged: .untracked)
                }
            }
        }

        let head: GitHead
        if let name = headName {
            if name == "(detached)" {
                let short = headOID.map { String($0.prefix(7)) } ?? "HEAD"
                head = .detached(shortSHA: short)
            } else if headOID == nil {
                head = .unborn(name: name)
            } else {
                head = .branch(name: name)
            }
        } else if let oid = headOID {
            head = .detached(shortSHA: String(oid.prefix(7)))
        } else {
            head = .unborn(name: "main")
        }

        return StatusResult(head: head, headOID: headOID, files: files)
    }

    private static func parseXY(_ ch: Character?) -> GitChangeKind? {
        guard let ch, ch != "." else { return nil }
        switch ch {
        case "M": return .modified
        case "A": return .added
        case "D": return .deleted
        case "R": return .renamed
        case "C": return .copied
        case "T": return .typeChanged
        default: return nil
        }
    }

    private static func parseSubmodule(_ sub: String) -> (Bool, String?) {
        guard sub.hasPrefix("S") else { return (false, nil) }
        let chars = Array(sub)
        var notes: [String] = []
        if chars.count > 1, chars[1] == "C" { notes.append("new commits") }
        if chars.count > 2, chars[2] == "M" { notes.append("modified") }
        if chars.count > 3, chars[3] == "U" { notes.append("untracked") }
        return (true, notes.isEmpty ? nil : notes.joined(separator: ", "))
    }

    /// Parses `git worktree list --porcelain` into `[branchName: worktreePath]`.
    public static func parseWorktrees(_ data: Data, excludingRoot: String? = nil) -> [String: String] {
        let text = String(decoding: data, as: UTF8.self)
        var map: [String: String] = [:]
        var currentPath: String?
        let excluded = excludingRoot.flatMap { Paths.canonical($0) ?? $0 }
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            if line.isEmpty {
                currentPath = nil
            } else if line.hasPrefix("worktree ") {
                currentPath = String(line.dropFirst("worktree ".count))
            } else if line.hasPrefix("branch refs/heads/"), let path = currentPath {
                let branch = String(line.dropFirst("branch refs/heads/".count))
                let canon = Paths.canonical(path) ?? path
                if excluded == nil || canon != excluded {
                    map[branch] = path
                }
            }
        }
        return map
    }

    /// Parses `git for-each-ref --format=%(refname)%00%(refname:short)%00%(objectname:short)%00%(HEAD)%00%(upstream:short) refs/heads refs/remotes`.
    public static func parseBranches(_ data: Data, worktreeBranches: [String: String]) -> [GitBranch] {
        let text = String(decoding: data, as: UTF8.self)
        var result: [GitBranch] = []
        for line in text.split(separator: "\n", omittingEmptySubsequences: true) {
            let fields = line.split(separator: "\0", omittingEmptySubsequences: false).map(String.init)
            guard fields.count >= 5 else { continue }
            let fullRef = fields[0]
            let shortName = fields[1]
            let shortSHA = fields[2]
            let isHead = fields[3] == "*"
            let upstream = fields[4].isEmpty ? nil : fields[4]
            let isRemote = fullRef.hasPrefix("refs/remotes/")
            // Exclude symbolic `*/HEAD` remote refs.
            if isRemote && (fullRef.hasSuffix("/HEAD") || shortName.hasSuffix("/HEAD")) { continue }
            let wt = isRemote ? nil : worktreeBranches[shortName]
            result.append(GitBranch(
                name: shortName, fullRef: fullRef, shortSHA: shortSHA,
                isHead: isHead, isRemote: isRemote, upstream: upstream, worktreePath: wt))
        }
        return result
    }

    /// Parses `git log ... -z --format=%H%x00%h%x00%an%x00%at%x00%D%x00%s` in strict 6-field NUL chunks.
    /// Note: `-z` appends a NUL after each record, so each commit occupies 6 NUL-separated fields
    /// (with the trailing NUL of the previous record separating commits).
    public static func parseCommitLog(_ data: Data) -> [GitCommit] {
        let fields = splitNUL(data)
        var commits: [GitCommit] = []
        var i = 0
        while i + 5 < fields.count {
            let hash = fields[i]
            if hash.isEmpty {
                i += 1
                continue
            }
            let shortHash = fields[i + 1]
            let author = fields[i + 2]
            let unix = TimeInterval(fields[i + 3]) ?? 0
            let refs = fields[i + 4]
            let subject = fields[i + 5]
            commits.append(GitCommit(
                hash: hash, shortHash: shortHash, author: author,
                timestamp: Date(timeIntervalSince1970: unix), refs: refs, subject: subject))
            i += 6
        }
        return commits
    }

    /// Parses `git diff-tree --no-commit-id --name-status -M -r -z --root -m --first-parent <hash>`.
    public static func parseCommitFiles(_ data: Data) -> [GitCommitFile] {
        let fields = splitNUL(data)
        var files: [GitCommitFile] = []
        var i = 0
        while i < fields.count {
            let status = fields[i]
            i += 1
            if status.isEmpty { continue }
            let code = status.first
            if code == "R" || code == "C" {
                guard i + 1 < fields.count else { break }
                let oldPath = fields[i]
                let newPath = fields[i + 1]
                i += 2
                let kind: GitChangeKind = code == "R" ? .renamed : .copied
                files.append(GitCommitFile(repoPath: newPath, parentPath: oldPath, kind: kind))
            } else {
                guard i < fields.count else { break }
                let path = fields[i]
                i += 1
                let kind: GitChangeKind
                switch code {
                case "A": kind = .added
                case "D": kind = .deleted
                case "T": kind = .typeChanged
                default: kind = .modified
                }
                files.append(GitCommitFile(repoPath: path, parentPath: path, kind: kind))
            }
        }
        return files
    }

    /// Parses `git diff -U3` output into header (with mode-change lines stripped) and hunks.
    public static func parseUnifiedDiff(_ text: String) -> GitUnifiedDiff {
        let lines = splitLinesPreservingEndings(text)
        var headerLines: [String] = []
        var hasModeChange = false
        var hunks: [GitUnifiedHunk] = []
        var i = 0

        // Collect header up to first `@@`
        while i < lines.count && !lines[i].hasPrefix("@@ ") {
            let line = lines[i]
            if line.hasPrefix("old mode ") || line.hasPrefix("new mode ") {
                hasModeChange = true
            } else {
                headerLines.append(line)
            }
            i += 1
        }

        // Parse each `@@ -oldStart,oldCount +newStart,newCount @@` hunk
        while i < lines.count {
            guard lines[i].hasPrefix("@@ ") else {
                i += 1
                continue
            }
            let hunkHeader = lines[i]
            guard let parsed = parseHunkHeader(hunkHeader) else {
                i += 1
                continue
            }
            var rawLines = [hunkHeader]
            i += 1
            var oldLine = parsed.oldStart
            var newLine = parsed.newStart
            var firstOld: Int?
            var lastOld: Int?
            var firstNew: Int?
            var lastNew: Int?
            var anchorOld: Int?
            var anchorNew: Int?
            var oldLines: [String] = []
            var newLines: [String] = []
            var inChange = false
            var groups = 0

            while i < lines.count && !lines[i].hasPrefix("@@ ") && !lines[i].hasPrefix("diff --git ") {
                let line = lines[i]
                rawLines.append(line)
                if line.hasPrefix("-") {
                    if !inChange {
                        inChange = true
                        groups += 1
                    }
                    if anchorOld == nil { anchorOld = oldLine }
                    if anchorNew == nil { anchorNew = newLine }
                    if firstOld == nil { firstOld = oldLine }
                    lastOld = oldLine
                    oldLines.append(stripDiffPrefixAndNewline(line))
                    oldLine += 1
                } else if line.hasPrefix("+") {
                    if !inChange {
                        inChange = true
                        groups += 1
                    }
                    if anchorOld == nil { anchorOld = oldLine }
                    if anchorNew == nil { anchorNew = newLine }
                    if firstNew == nil { firstNew = newLine }
                    lastNew = newLine
                    newLines.append(stripDiffPrefixAndNewline(line))
                    newLine += 1
                } else if line.hasPrefix(" ") {
                    inChange = false
                    oldLine += 1
                    newLine += 1
                }
                i += 1
            }

            let cOldStart = firstOld ?? max(0, (anchorOld ?? parsed.oldStart) - 1)
            let cOldCount = firstOld.map { (lastOld ?? $0) - $0 + 1 } ?? 0
            let cNewStart = firstNew ?? max(0, (anchorNew ?? parsed.newStart) - 1)
            let cNewCount = firstNew.map { (lastNew ?? $0) - $0 + 1 } ?? 0
            hunks.append(GitUnifiedHunk(
                oldStart: parsed.oldStart, oldCount: parsed.oldCount,
                newStart: parsed.newStart, newCount: parsed.newCount,
                changedOldStart: cOldStart, changedOldCount: cOldCount,
                changedNewStart: cNewStart, changedNewCount: cNewCount,
                oldLines: oldLines, newLines: newLines,
                rawText: rawLines.joined(),
                changeGroupCount: groups))
        }

        return GitUnifiedDiff(header: headerLines.joined(), hasModeChange: hasModeChange, hunks: hunks)
    }

    private static func parseHunkHeader(_ line: String) -> (oldStart: Int, oldCount: Int, newStart: Int, newCount: Int)? {
        // Format: @@ -a,b +c,d @@ ...
        guard let regex = try? NSRegularExpression(pattern: #"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@"#),
            let match = regex.firstMatch(in: line, range: NSRange(line.startIndex..., in: line))
        else { return nil }
        func intAt(_ idx: Int, default def: Int) -> Int {
            let r = match.range(at: idx)
            guard r.location != NSNotFound, let sr = Range(r, in: line) else { return def }
            return Int(line[sr]) ?? def
        }
        return (intAt(1, default: 0), intAt(2, default: 1), intAt(3, default: 0), intAt(4, default: 1))
    }

    private static func stripDiffPrefixAndNewline(_ line: String) -> String {
        var s = line.dropFirst()
        if s.hasSuffix("\n") { s = s.dropLast() }
        if s.hasSuffix("\r") { s = s.dropLast() }
        return String(s)
    }

    private static func splitLinesPreservingEndings(_ text: String) -> [String] {
        // Split strictly on LF byte (0x0A) so CRLF lines are never merged by Swift's grapheme clustering.
        let utf8 = text.utf8
        var result: [String] = []
        var start = utf8.startIndex
        var idx = start
        while idx < utf8.endIndex {
            if utf8[idx] == 0x0A {
                let next = utf8.index(after: idx)
                result.append(String(decoding: utf8[start..<next], as: UTF8.self))
                start = next
                idx = next
            } else {
                idx = utf8.index(after: idx)
            }
        }
        if start < utf8.endIndex {
            result.append(String(decoding: utf8[start..<utf8.endIndex], as: UTF8.self))
        }
        return result
    }

    static func splitNUL(_ data: Data) -> [String] {
        guard !data.isEmpty else { return [] }
        var result: [String] = []
        var start = data.startIndex
        for idx in data.indices where data[idx] == 0 {
            result.append(String(decoding: data[start..<idx], as: UTF8.self))
            start = data.index(after: idx)
        }
        if start < data.endIndex {
            result.append(String(decoding: data[start..<data.endIndex], as: UTF8.self))
        }
        return result
    }
}
