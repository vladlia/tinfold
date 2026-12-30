import Foundation

/// Pure filesystem-only multi-repo discovery (zero Git subprocesses before trust approval).
public enum GitDiscovery {
    private static let skippedDirectories: Set<String> = [
        "node_modules", ".build", "build", "target", ".swiftpm",
        ".venv", "__pycache__", "DerivedData", ".Trash", ".git",
    ]

    /// Discovers candidate Git repositories at, above, and below `workspaceRoots`.
    /// Never invokes Git and never follows directory symlinks recursively.
    public static func discover(workspaceRoots: [String]) -> [GitCandidate] {
        let fm = FileManager.default
        let canonicalRoots = workspaceRoots.map { Paths.canonical($0) ?? $0 }
        var rootsByRepo: [String: Set<String>] = [:]

        for root in canonicalRoots {
            // 1. Ancestor check: walk upward toward `/` looking for `.git` dir or `gitdir:` file.
            var probe = root
            while true {
                if hasGitMarker(at: probe, fm: fm) {
                    let repoRoot = Paths.canonical(probe) ?? probe
                    rootsByRepo[repoRoot, default: []].insert(root)
                    break
                }
                let parent = Paths.parent(probe)
                if parent == probe || parent.isEmpty { break }
                probe = parent
            }

            // 2. Descendant scan: walk workspace root without following symlinks.
            // Intentionally does NOT skip `.worktrees` so linked worktrees are discovered.
            scanDescendants(of: root, workspaceRoot: root, fm: fm, rootsByRepo: &rootsByRepo)
        }

        return rootsByRepo.keys.sorted().map { repoRoot in
            let attached = Array(rootsByRepo[repoRoot] ?? []).sorted()
            let extendsOutside = !attached.contains(where: { Paths.contains($0, repoRoot) })
            return GitCandidate(
                canonicalRoot: repoRoot,
                workspaceRoots: attached,
                extendsOutsideWorkspace: extendsOutside)
        }
    }

    private static func scanDescendants(
        of dir: String, workspaceRoot: String, fm: FileManager, rootsByRepo: inout [String: Set<String>]
    ) {
        let url = URL(fileURLWithPath: dir)
        guard let entries = try? fm.contentsOfDirectory(
            at: url,
            includingPropertiesForKeys: [.isDirectoryKey, .isSymbolicLinkKey],
            options: []
        ) else { return }

        for entry in entries {
            let name = entry.lastPathComponent
            if skippedDirectories.contains(name) { continue }
            guard let values = try? entry.resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey]),
                values.isDirectory == true,
                values.isSymbolicLink != true
            else { continue }

            let path = entry.path
            if hasGitMarker(at: path, fm: fm) {
                let repoRoot = Paths.canonical(path) ?? path
                rootsByRepo[repoRoot, default: []].insert(workspaceRoot)
            }
            scanDescendants(of: path, workspaceRoot: workspaceRoot, fm: fm, rootsByRepo: &rootsByRepo)
        }
    }

    /// Checks whether `dir/.git` exists as a directory or as a file containing `gitdir:`.
    public static func hasGitMarker(at dir: String, fm: FileManager = .default) -> Bool {
        let gitPath = Paths.join(dir, ".git")
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: gitPath, isDirectory: &isDir) else { return false }
        if isDir.boolValue { return true }
        guard let handle = FileHandle(forReadingAtPath: gitPath) else { return false }
        defer { try? handle.close() }
        let prefix = handle.readData(ofLength: 64)
        let text = String(decoding: prefix, as: UTF8.self)
        return text.hasPrefix("gitdir:")
    }

    /// Detects active Git merge/rebase/cherry-pick/revert state from files inside `gitDir`.
    public static func detectOperationState(gitDir: String, fm: FileManager = .default) -> GitOperationState {
        if fm.fileExists(atPath: Paths.join(gitDir, "MERGE_HEAD")) { return .merging }
        if fm.fileExists(atPath: Paths.join(gitDir, "rebase-merge"))
            || fm.fileExists(atPath: Paths.join(gitDir, "rebase-apply"))
        { return .rebasing }
        if fm.fileExists(atPath: Paths.join(gitDir, "CHERRY_PICK_HEAD")) { return .cherryPicking }
        if fm.fileExists(atPath: Paths.join(gitDir, "REVERT_HEAD")) { return .reverting }
        return .none
    }

    /// Computes a read-only fingerprint of `.git/index` (stat mtime + size + headOID) without writing to `.git/objects`.
    public static func indexFingerprint(gitDir: String, headOID: String?) -> String {
        let indexPath = Paths.join(gitDir, "index")
        guard let attrs = try? FileManager.default.attributesOfItem(atPath: indexPath) else {
            return "\(headOID ?? "none"):no-index"
        }
        let size = (attrs[.size] as? NSNumber)?.int64Value ?? 0
        let mtime = (attrs[.modificationDate] as? Date)?.timeIntervalSince1970 ?? 0
        let inode = (attrs[.systemFileNumber] as? NSNumber)?.uint64Value ?? 0
        return "\(headOID ?? "none"):\(inode):\(size):\(String(format: "%.6f", mtime))"
    }
}
