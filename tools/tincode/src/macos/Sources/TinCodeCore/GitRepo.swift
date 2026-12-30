import Foundation

/// Observable per-repository Git state owned by `GitService`.
@MainActor @Observable public final class GitRepo: Identifiable {
    public nonisolated let id: String
    public let root: String
    public var gitDir: String
    public var commonDir: String
    public var workspaceRoots: [String]
    public let extendsOutsideWorkspace: Bool
    public let name: String
    public let relativePath: String

    public var trustState: GitTrustState
    public var head: GitHead = .unborn(name: "main")
    public var operationState: GitOperationState = .none
    public var files: [String: GitFileStatus] = [:]
    /// Canonical filesystem path -> `GitFileStatus` for O(1) `FilesPane` lookup.
    public var canonicalIndex: [String: GitFileStatus] = [:]
    /// Ancestor folder canonical paths containing any non-ignored change.
    public var dirtyFolders: Set<String> = []
    public var conflicted: [GitChangedFile] = []
    public var staged: [GitChangedFile] = []
    public var unstaged: [GitChangedFile] = []
    public var untracked: [GitChangedFile] = []
    public var worktreeBranches: [String: String] = [:]
    public var indexRevision: GitIndexRevision = .empty

    public var branches: [GitBranch] = []
    public var history: [GitCommit] = []
    public var hasMoreHistory = false
    public var historyStartOID: String?
    public var expandedCommitFiles: [String: [GitCommitFile]] = [:]
    @ObservationIgnored var expandedCommitOrder: [String] = []

    public var isRefreshing = false
    public var lastError: String?

    public static let maxExpandedCommits = 20

    public init(candidate: GitCandidate, workspaceRoots allRoots: [String], trustState: GitTrustState) {
        self.id = candidate.canonicalRoot
        self.root = candidate.canonicalRoot
        let defaultGitDir = Paths.join(candidate.canonicalRoot, ".git")
        self.gitDir = defaultGitDir
        self.commonDir = defaultGitDir
        self.workspaceRoots = candidate.workspaceRoots
        self.extendsOutsideWorkspace = candidate.extendsOutsideWorkspace
        self.name = Paths.name(candidate.canonicalRoot)
        self.trustState = trustState
        self.relativePath = Self.computeRelativePath(repoRoot: candidate.canonicalRoot, workspaceRoots: allRoots)
    }

    public var totalChangeCount: Int {
        conflicted.count + staged.count + unstaged.count + untracked.count
    }

    public var isTrusted: Bool { trustState == .trusted }

    public var displayLabel: String {
        if relativePath.isEmpty || relativePath == "." {
            return "\(name) · \(head.displayName)"
        }
        return "\(relativePath) · \(head.displayName)"
    }

    public func status(forCanonicalPath path: String) -> GitFileStatus? {
        canonicalIndex[path]
    }

    public func hasDirtyChildren(folderPath: String) -> Bool {
        dirtyFolders.contains(folderPath)
    }

    public func apply(
        status: GitParsers.StatusResult,
        operationState: GitOperationState,
        worktreeBranches: [String: String],
        indexFingerprint: String
    ) {
        self.head = status.head
        self.operationState = operationState
        self.files = status.files
        self.worktreeBranches = worktreeBranches
        self.indexRevision = GitIndexRevision(
            headOID: status.headOID,
            indexFingerprint: indexFingerprint,
            generation: indexRevision.generation + 1)

        var byCanonical: [String: GitFileStatus] = [:]
        var dirty: Set<String> = []
        var conf: [GitChangedFile] = []
        var stg: [GitChangedFile] = []
        var unstg: [GitChangedFile] = []
        var untrk: [GitChangedFile] = []
        let fm = FileManager.default

        for repoPath in status.files.keys.sorted() {
            guard let entry = status.files[repoPath] else { continue }
            let full = Paths.join(root, repoPath)
            let canon = Paths.canonical(full) ?? full
            byCanonical[canon] = entry
            let outside = !workspaceRoots.contains(where: { Paths.contains($0, canon) })

            // Populate ancestor dirty folders.
            var folder = Paths.parent(canon)
            while Paths.contains(root, folder) {
                if !dirty.insert(folder).inserted { break }
                let parent = Paths.parent(folder)
                if parent == folder || parent.isEmpty { break }
                folder = parent
            }

            var isDir: ObjCBool = false
            let exists = fm.fileExists(atPath: full, isDirectory: &isDir)
            let isDirectory = exists && isDir.boolValue

            if entry.staged == .conflicted || entry.unstaged == .conflicted {
                conf.append(GitChangedFile(
                    repositoryID: id, repoPath: repoPath, originalRepoPath: entry.originalRepoPath,
                    section: .conflicted, kind: .conflicted, isSubmodule: entry.isSubmodule,
                    submoduleSummary: entry.submoduleSummary, isDirectory: isDirectory, outsideWorkspace: outside))
            } else {
                if let s = entry.staged {
                    stg.append(GitChangedFile(
                        repositoryID: id, repoPath: repoPath, originalRepoPath: entry.originalRepoPath,
                        section: .staged, kind: s, isSubmodule: entry.isSubmodule,
                        submoduleSummary: entry.submoduleSummary, isDirectory: isDirectory, outsideWorkspace: outside))
                }
                if let u = entry.unstaged {
                    if u == .untracked {
                        untrk.append(GitChangedFile(
                            repositoryID: id, repoPath: repoPath, originalRepoPath: nil,
                            section: .untracked, kind: .untracked, isSubmodule: entry.isSubmodule,
                            submoduleSummary: entry.submoduleSummary, isDirectory: isDirectory, outsideWorkspace: outside))
                    } else {
                        unstg.append(GitChangedFile(
                            repositoryID: id, repoPath: repoPath, originalRepoPath: entry.originalRepoPath,
                            section: .unstaged, kind: u, isSubmodule: entry.isSubmodule,
                            submoduleSummary: entry.submoduleSummary, isDirectory: isDirectory, outsideWorkspace: outside))
                    }
                }
            }
        }

        self.canonicalIndex = byCanonical
        self.dirtyFolders = dirty
        self.conflicted = conf
        self.staged = stg
        self.unstaged = unstg
        self.untracked = untrk
        self.lastError = nil
    }

    func recordExpandedCommit(_ hash: String, files: [GitCommitFile]) {
        expandedCommitFiles[hash] = files
        expandedCommitOrder.removeAll { $0 == hash }
        expandedCommitOrder.append(hash)
        while expandedCommitOrder.count > Self.maxExpandedCommits {
            let evicted = expandedCommitOrder.removeFirst()
            expandedCommitFiles.removeValue(forKey: evicted)
        }
    }

    func resetHistory() {
        history = []
        hasMoreHistory = false
        historyStartOID = nil
        expandedCommitFiles = [:]
        expandedCommitOrder = []
    }

    private static func computeRelativePath(repoRoot: String, workspaceRoots: [String]) -> String {
        for ws in workspaceRoots {
            let canonWS = Paths.canonical(ws) ?? ws
            if repoRoot == canonWS { return "" }
            if Paths.contains(canonWS, repoRoot) {
                return String(repoRoot.dropFirst(canonWS.count + 1))
            }
        }
        return Paths.name(repoRoot)
    }
}
