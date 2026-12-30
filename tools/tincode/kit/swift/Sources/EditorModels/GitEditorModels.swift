import Foundation

/// A single contiguous diff hunk computed between a base text and the live editor buffer.
public struct GitHunk: Identifiable, Codable, Equatable, Sendable {
    public enum Kind: String, Codable, Equatable, Sendable {
        case added
        case modified
        case deleted
    }

    public let id: String
    public let kind: Kind
    /// 1-based start line in the base document (or insertion anchor when `oldCount == 0`).
    public let oldStart: Int
    public let oldCount: Int
    /// 1-based start line in the modified document (or deletion anchor when `newCount == 0`).
    public let newStart: Int
    public let newCount: Int
    public let oldLines: [String]
    public let newLines: [String]
    /// Whether the old document ended with a newline (used for exact Revert Hunk).
    public let oldEndedWithNewline: Bool

    public init(
        id: String, kind: Kind, oldStart: Int, oldCount: Int, newStart: Int, newCount: Int,
        oldLines: [String], newLines: [String], oldEndedWithNewline: Bool = true
    ) {
        self.id = id
        self.kind = kind
        self.oldStart = oldStart
        self.oldCount = oldCount
        self.newStart = newStart
        self.newCount = newCount
        self.oldLines = oldLines
        self.newLines = newLines
        self.oldEndedWithNewline = oldEndedWithNewline
    }

    /// The 1-based line in the editor where a gutter marker or jump lands.
    public var displayLine: Int { max(1, newStart) }

    public var bridgePayload: [String: Any] {
        [
            "id": id,
            "kind": kind.rawValue,
            "oldStart": oldStart,
            "oldCount": oldCount,
            "newStart": newStart,
            "newCount": newCount,
            "oldLines": oldLines,
            "newLines": newLines,
            "oldEndedWithNewline": oldEndedWithNewline,
        ]
    }
}

/// Identifies the exact buffer + Git index state a set of hunks or diff view was computed against.
public struct GitDiffRevision: Codable, Equatable, Sendable {
    public let repositoryID: String
    public let repoPath: String
    public let bufferID: UUID
    public let bufferVersion: Int
    public let indexBlobID: String?
    public let headID: String?

    public init(
        repositoryID: String, repoPath: String, bufferID: UUID, bufferVersion: Int,
        indexBlobID: String?, headID: String?
    ) {
        self.repositoryID = repositoryID
        self.repoPath = repoPath
        self.bufferID = bufferID
        self.bufferVersion = bufferVersion
        self.indexBlobID = indexBlobID
        self.headID = headID
    }

    public var bridgePayload: [String: Any] {
        var out: [String: Any] = [
            "repositoryID": repositoryID,
            "repoPath": repoPath,
            "bufferID": bufferID.uuidString,
            "bufferVersion": bufferVersion,
        ]
        if let indexBlobID { out["indexBlobID"] = indexBlobID }
        if let headID { out["headID"] = headID }
        return out
    }

    public init?(bridge payload: Any?) {
        guard let dict = payload as? [String: Any],
            let repositoryID = dict["repositoryID"] as? String,
            let repoPath = dict["repoPath"] as? String,
            let idStr = dict["bufferID"] as? String,
            let bufferID = UUID(uuidString: idStr),
            let bufferVersion = dict["bufferVersion"] as? Int
        else { return nil }
        self.repositoryID = repositoryID
        self.repoPath = repoPath
        self.bufferID = bufferID
        self.bufferVersion = bufferVersion
        self.indexBlobID = dict["indexBlobID"] as? String
        self.headID = dict["headID"] as? String
    }
}

/// Whether the editor shows normal source or an inline unified diff against a base text.
public enum EditorDiffView: Equatable, Sendable {
    case none
    case unified(baseText: String, readOnly: Bool, revision: GitDiffRevision)

    public var bridgePayload: Any {
        switch self {
        case .none:
            return NSNull()
        case .unified(let baseText, let readOnly, let revision):
            return [
                "baseText": baseText,
                "readOnly": readOnly,
                "revision": revision.bridgePayload,
            ] as [String: Any]
        }
    }
}
