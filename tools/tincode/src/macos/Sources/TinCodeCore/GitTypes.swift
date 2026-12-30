import EditorModels
import Foundation

public enum GitChangeKind: String, Codable, Sendable, Equatable, Hashable {
    case modified = "M"
    case added = "A"
    case deleted = "D"
    case renamed = "R"
    case copied = "C"
    case typeChanged = "T"
    case untracked = "U"
    case conflicted = "!"
}

public struct GitFileStatus: Sendable, Equatable {
    public let repoPath: String
    public let staged: GitChangeKind?
    public let unstaged: GitChangeKind?
    public let originalRepoPath: String?
    public let isSubmodule: Bool
    public let submoduleSummary: String?
    public let isIntentToAdd: Bool

    public init(
        repoPath: String, staged: GitChangeKind?, unstaged: GitChangeKind?,
        originalRepoPath: String? = nil, isSubmodule: Bool = false,
        submoduleSummary: String? = nil, isIntentToAdd: Bool = false
    ) {
        self.repoPath = repoPath
        self.staged = staged
        self.unstaged = unstaged
        self.originalRepoPath = originalRepoPath
        self.isSubmodule = isSubmodule
        self.submoduleSummary = submoduleSummary
        self.isIntentToAdd = isIntentToAdd
    }

    /// Priority badge for FilesPane: conflicted > unstaged > staged.
    public var badge: GitChangeKind? {
        if staged == .conflicted || unstaged == .conflicted { return .conflicted }
        if let unstaged { return unstaged }
        return staged
    }
}

public enum GitHead: Sendable, Equatable {
    case branch(name: String)
    case detached(shortSHA: String)
    case unborn(name: String)

    public var displayName: String {
        switch self {
        case .branch(let name): name
        case .detached(let sha): "detached @ \(sha)"
        case .unborn(let name): "\(name) (unborn)"
        }
    }

    public var branchName: String? {
        switch self {
        case .branch(let name), .unborn(let name): name
        case .detached: nil
        }
    }
}

public enum GitOperationState: String, Sendable, Equatable {
    case none
    case merging
    case rebasing
    case cherryPicking
    case reverting

    public var label: String {
        switch self {
        case .none: ""
        case .merging: "Merge in progress"
        case .rebasing: "Rebase in progress"
        case .cherryPicking: "Cherry-pick in progress"
        case .reverting: "Revert in progress"
        }
    }
}

public enum GitTrustState: Sendable, Equatable {
    case unknown
    case trusted
    case denied
    case ownershipError(String)
}

public struct GitIndexRevision: Sendable, Equatable {
    public let headOID: String?
    public let indexFingerprint: String
    public let generation: Int

    public init(headOID: String?, indexFingerprint: String, generation: Int = 0) {
        self.headOID = headOID
        self.indexFingerprint = indexFingerprint
        self.generation = generation
    }

    public static let empty = GitIndexRevision(headOID: nil, indexFingerprint: "", generation: 0)
}

public struct GitChangedFile: Identifiable, Sendable, Equatable {
    public enum Section: String, Sendable, Equatable {
        case conflicted
        case staged
        case unstaged
        case untracked
    }

    public let repositoryID: String
    public let repoPath: String
    public let originalRepoPath: String?
    public let section: Section
    public let kind: GitChangeKind
    public let isSubmodule: Bool
    public let submoduleSummary: String?
    public let isDirectory: Bool
    public let outsideWorkspace: Bool

    public var id: String { "\(repositoryID)|\(section.rawValue)|\(repoPath)" }
    public var fileName: String { Paths.name(repoPath) }
    public var folder: String {
        let dir = (repoPath as NSString).deletingLastPathComponent
        return dir == "." ? "" : dir
    }

    public init(
        repositoryID: String, repoPath: String, originalRepoPath: String? = nil,
        section: Section, kind: GitChangeKind, isSubmodule: Bool = false,
        submoduleSummary: String? = nil, isDirectory: Bool = false, outsideWorkspace: Bool = false
    ) {
        self.repositoryID = repositoryID
        self.repoPath = repoPath
        self.originalRepoPath = originalRepoPath
        self.section = section
        self.kind = kind
        self.isSubmodule = isSubmodule
        self.submoduleSummary = submoduleSummary
        self.isDirectory = isDirectory
        self.outsideWorkspace = outsideWorkspace
    }
}

public struct GitBranch: Identifiable, Sendable, Equatable {
    public let name: String
    public let fullRef: String
    public let shortSHA: String
    public let isHead: Bool
    public let isRemote: Bool
    public let upstream: String?
    public let worktreePath: String?

    public var id: String { fullRef }

    public init(
        name: String, fullRef: String, shortSHA: String, isHead: Bool, isRemote: Bool,
        upstream: String? = nil, worktreePath: String? = nil
    ) {
        self.name = name
        self.fullRef = fullRef
        self.shortSHA = shortSHA
        self.isHead = isHead
        self.isRemote = isRemote
        self.upstream = upstream
        self.worktreePath = worktreePath
    }
}

public struct GitCommit: Identifiable, Sendable, Equatable {
    public let hash: String
    public let shortHash: String
    public let author: String
    public let timestamp: Date
    public let refs: String
    public let subject: String

    public var id: String { hash }

    public init(hash: String, shortHash: String, author: String, timestamp: Date, refs: String, subject: String) {
        self.hash = hash
        self.shortHash = shortHash
        self.author = author
        self.timestamp = timestamp
        self.refs = refs
        self.subject = subject
    }
}

public struct GitCommitFile: Identifiable, Sendable, Equatable {
    public let repoPath: String
    public let parentPath: String?
    public let kind: GitChangeKind

    public var id: String { "\(kind.rawValue):\(repoPath)" }

    public init(repoPath: String, parentPath: String? = nil, kind: GitChangeKind) {
        self.repoPath = repoPath
        self.parentPath = parentPath
        self.kind = kind
    }
}

/// Discriminator keeping `OpenFile` strictly for filesystem-backed files.
public enum EditorTab: Identifiable {
    case file(OpenFile)
    case snapshot(GitSnapshot)

    public var id: UUID {
        switch self {
        case .file(let f): f.id
        case .snapshot(let s): s.id
        }
    }

    @MainActor public var title: String {
        switch self {
        case .file(let f): f.name
        case .snapshot(let s): s.title
        }
    }
}

/// Read-only diff tab backed by Git blobs (Staged, Deleted Working, or Historical Commit).
public struct GitSnapshot: Identifiable, Equatable, Sendable {
    public enum Kind: Equatable, Sendable {
        case staged(repositoryID: String, repoPath: String, originalRepoPath: String?, headOID: String?, indexBlobID: String?)
        case deletedWorking(repositoryID: String, repoPath: String, indexBlobID: String?)
        case commit(repositoryID: String, hash: String, shortHash: String, subject: String, repoPath: String, parentPath: String?)

        public var repositoryID: String {
            switch self {
            case .staged(let id, _, _, _, _), .deletedWorking(let id, _, _), .commit(let id, _, _, _, _, _): id
            }
        }

        public var repoPath: String {
            switch self {
            case .staged(_, let p, _, _, _), .deletedWorking(_, let p, _), .commit(_, _, _, _, let p, _): p
            }
        }
    }

    public let id: UUID
    public let kind: Kind
    public let title: String
    public let language: String
    public var baseText: String
    public var modifiedText: String
    public let isBinaryOrTooLarge: Bool
    public let placeholderMessage: String?

    public init(
        id: UUID = UUID(), kind: Kind, title: String, language: String,
        baseText: String, modifiedText: String, isBinaryOrTooLarge: Bool = false,
        placeholderMessage: String? = nil
    ) {
        self.id = id
        self.kind = kind
        self.title = title
        self.language = language
        self.baseText = baseText
        self.modifiedText = modifiedText
        self.isBinaryOrTooLarge = isBinaryOrTooLarge
        self.placeholderMessage = placeholderMessage
    }
}

/// Candidate repository discovered via filesystem inspection before any Git subprocess runs.
public struct GitCandidate: Sendable, Equatable {
    public let canonicalRoot: String
    public let workspaceRoots: [String]
    public let extendsOutsideWorkspace: Bool
}

public enum GitError: LocalizedError, Sendable, Equatable {
    case notAvailable(String)
    case untrusted(String)
    case ownershipError(String)
    case commandFailed(String)
    case ambiguousHunk(String)
    case staleRevision(String)
    case blocked(String)

    public var errorDescription: String? {
        switch self {
        case .notAvailable(let m), .untrusted(let m), .ownershipError(let m),
            .commandFailed(let m), .ambiguousHunk(let m), .staleRevision(let m), .blocked(let m):
            m
        }
    }
}

/// Parsed single hunk from `git diff -U3` output for exact-correspondence partial staging/unstaging.
public struct GitUnifiedHunk: Sendable, Equatable {
    public let oldStart: Int
    public let oldCount: Int
    public let newStart: Int
    public let newCount: Int
    /// Exact changed range in the old file (excluding leading/trailing context).
    public let changedOldStart: Int
    public let changedOldCount: Int
    /// Exact changed range in the new file (excluding leading/trailing context).
    public let changedNewStart: Int
    public let changedNewCount: Int
    public let oldLines: [String]
    public let newLines: [String]
    /// The complete unified hunk text starting with `@@ ... @@\n`.
    public let rawText: String
    /// Number of separate contiguous change groups inside this `-U3` hunk.
    public let changeGroupCount: Int
}

public struct GitUnifiedDiff: Sendable, Equatable {
    /// Clean patch header with any `old mode` / `new mode` lines stripped.
    public let header: String
    public let hasModeChange: Bool
    public let hunks: [GitUnifiedHunk]
}
