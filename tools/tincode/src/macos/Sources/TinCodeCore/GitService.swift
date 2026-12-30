import EditorModels
import Foundation

/// Per-workspace Git service managing multi-repo discovery, trust, watching, status, blobs, and history.
@MainActor @Observable public final class GitService {
    public static let maxBlobTextBytes = 10 * 1024 * 1024
    public static let historyPageSize = 50
    static let trustLaunch = Launch(program: "git", arguments: [], options: nil)

    public private(set) var repos: [GitRepo] = []
    public private(set) var unavailabilityReason: String?
    public var activeRepoID: String?

    /// Prompts the user before running Git in an untrusted repository. Nil denies silently until explicitly trusted.
    @ObservationIgnored public var askTrust: ((GitRepo) async -> Bool?)?

    @ObservationIgnored unowned let workspace: Workspace
    @ObservationIgnored private var discoveryGeneration = 0
    @ObservationIgnored private var discoveryTask: Task<Void, Never>?
    @ObservationIgnored private var refreshTasks: [String: Task<Void, Never>] = [:]
    @ObservationIgnored private var pendingRefresh: Set<String> = []
    @ObservationIgnored private var debounceTasks: [String: Task<Void, Never>] = [:]
    @ObservationIgnored private var metaWatcher: Watcher?
    @ObservationIgnored private var watchedMetaFolders: [String] = []
    @ObservationIgnored private var promptedRepos: Set<String> = []

    init(workspace: Workspace) {
        self.workspace = workspace
    }

    public var coordinator: GitCoordinator { workspace.app.git }

    public var totalChangeCount: Int {
        repos.reduce(0) { $0 + $1.totalChangeCount }
    }

    /// The currently active repo (owning the selected file, or last explicitly selected, or first discovered).
    public var activeRepo: GitRepo? {
        if let file = workspace.selected, let owned = repo(owning: file.path) {
            return owned
        }
        if let id = activeRepoID, let found = repos.first(where: { $0.id == id }) {
            return found
        }
        return repos.first
    }

    /// Deepest containing repository owns any file beneath it (§2.2).
    public func repo(owning canonicalPath: String) -> GitRepo? {
        let canon = Paths.canonical(canonicalPath) ?? canonicalPath
        return repos
            .filter { Paths.contains($0.root, canon) }
            .max(by: { $0.root.count < $1.root.count })
    }

    public func repoPath(of canonicalPath: String, in repo: GitRepo) -> String? {
        let canon = Paths.canonical(canonicalPath) ?? canonicalPath
        guard Paths.contains(repo.root, canon), canon != repo.root else { return nil }
        return String(canon.dropFirst(repo.root.count + 1))
    }

    public func status(forCanonicalPath path: String) -> GitFileStatus? {
        guard let r = repo(owning: path), r.isTrusted else { return nil }
        return r.status(forCanonicalPath: path)
    }

    public func hasDirtyChildren(folderPath: String) -> Bool {
        let canon = Paths.canonical(folderPath) ?? folderPath
        return repos.contains { $0.isTrusted && $0.hasDirtyChildren(folderPath: canon) }
    }

    public func repoAtRoot(_ path: String) -> GitRepo? {
        let canon = Paths.canonical(path) ?? path
        return repos.first { $0.root == canon }
    }

    public func stop() {
        discoveryGeneration += 1
        discoveryTask?.cancel()
        for task in refreshTasks.values { task.cancel() }
        for task in debounceTasks.values { task.cancel() }
        refreshTasks = [:]
        debounceTasks = [:]
        pendingRefresh = []
        metaWatcher = nil
        watchedMetaFolders = []
    }

    // MARK: - Discovery & Trust

    public func discover() {
        discoveryGeneration += 1
        let gen = discoveryGeneration
        let roots = workspace.roots
        discoveryTask?.cancel()
        guard !roots.isEmpty else {
            repos = []
            activeRepoID = nil
            updateMetaWatcher()
            return
        }
        discoveryTask = Task { @MainActor [weak self] in
            guard let self else { return }
            let pathFolders = await workspace.shellFolders()
            let availability = await coordinator.ensureGit(pathFolders: pathFolders)
            guard !Task.isCancelled, self.discoveryGeneration == gen else { return }
            switch availability {
            case .unavailable(let reason):
                self.unavailabilityReason = reason
                self.repos = []
                self.updateMetaWatcher()
                return
            case .available, .unknown:
                self.unavailabilityReason = nil
            }

            let candidates = await Task.detached {
                GitDiscovery.discover(workspaceRoots: roots)
            }.value
            guard !Task.isCancelled, self.discoveryGeneration == gen else { return }

            let existingByID = Dictionary(uniqueKeysWithValues: self.repos.map { ($0.id, $0) })
            var updated: [GitRepo] = []
            for cand in candidates {
                if let prev = existingByID[cand.canonicalRoot] {
                    prev.workspaceRoots = cand.workspaceRoots
                    updated.append(prev)
                } else {
                    let decision = workspace.app.languages.isAllowed(
                        Self.trustLaunch, in: cand.canonicalRoot, for: .gitRepository)
                    let trust: GitTrustState = switch decision {
                    case true?: .trusted
                    case false?: .denied
                    case nil: .unknown
                    }
                    updated.append(GitRepo(candidate: cand, workspaceRoots: roots, trustState: trust))
                }
            }
            self.repos = updated
            if let current = self.activeRepoID, !updated.contains(where: { $0.id == current }) {
                self.activeRepoID = updated.first?.id
            } else if self.activeRepoID == nil {
                self.activeRepoID = updated.first?.id
            }

            for repo in updated {
                if repo.trustState == .unknown {
                    await self.requestTrustIfNeeded(for: repo, generation: gen)
                } else if repo.trustState == .trusted {
                    await self.validateAndRefresh(repo, generation: gen)
                }
            }
            self.updateMetaWatcher()
        }
    }

    private func requestTrustIfNeeded(for repo: GitRepo, generation gen: Int) async {
        guard !promptedRepos.contains(repo.id), let askTrust else { return }
        promptedRepos.insert(repo.id)
        guard let allowed = await askTrust(repo) else { return }
        guard discoveryGeneration == gen, repos.contains(where: { $0.id == repo.id }) else { return }
        workspace.app.languages.remember(allowed, Self.trustLaunch, in: repo.root, for: .gitRepository)
        repo.trustState = allowed ? .trusted : .denied
        if allowed {
            await validateAndRefresh(repo, generation: gen)
            updateMetaWatcher()
        }
    }

    /// Explicitly prompts or trusts a previously denied/unknown repository from GitPane.
    public func trustRepository(_ repo: GitRepo) async {
        let allowed: Bool
        if let askTrust {
            guard let decision = await askTrust(repo) else { return }
            allowed = decision
        } else {
            allowed = true
        }
        workspace.app.languages.remember(allowed, Self.trustLaunch, in: repo.root, for: .gitRepository)
        repo.trustState = allowed ? .trusted : .denied
        if allowed {
            await validateAndRefresh(repo, generation: discoveryGeneration)
            updateMetaWatcher()
        }
    }

    /// Directly trusts a repository (used by tests or programmatic callers).
    public func setTrusted(_ allowed: Bool, for repo: GitRepo) async {
        workspace.app.languages.remember(allowed, Self.trustLaunch, in: repo.root, for: .gitRepository)
        repo.trustState = allowed ? .trusted : .denied
        if allowed {
            await validateAndRefresh(repo, generation: discoveryGeneration)
            updateMetaWatcher()
        }
    }

    private func validateAndRefresh(_ repo: GitRepo, generation gen: Int) async {
        let folders = await workspace.shellFolders()
        guard let exe = try? await coordinator.executable(pathFolders: folders) else { return }
        let root = repo.root
        do {
            let res = try await coordinator.runRead {
                try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + [
                        "-C", root, "rev-parse", "--show-toplevel", "--git-dir", "--git-common-dir",
                    ],
                    readOnly: true)
            }
            guard discoveryGeneration == gen, repos.contains(where: { $0.id == repo.id }) else { return }
            if !res.succeeded {
                if GitRunner.isOwnershipError(res.stderrString) {
                    repo.trustState = .ownershipError(res.stderrString)
                } else {
                    repo.lastError = res.stderrString
                }
                return
            }
            let lines = res.stdoutString.split(separator: "\n").map(String.init)
            if lines.count >= 3 {
                repo.gitDir = resolveGitPath(lines[1], relativeTo: root)
                repo.commonDir = resolveGitPath(lines[2], relativeTo: root)
            }
            await refresh(repo)
        } catch {
            if discoveryGeneration == gen { repo.lastError = error.localizedDescription }
        }
    }

    private func resolveGitPath(_ raw: String, relativeTo root: String) -> String {
        let full = raw.hasPrefix("/") ? raw : Paths.join(root, raw)
        return Paths.canonical(full) ?? full
    }

    // MARK: - Refresh & Watching

    /// Coalesced per-repo refresh (at most 1 running + 1 pending per repo).
    public func refresh(_ repo: GitRepo) async {
        guard repo.isTrusted else { return }
        if refreshTasks[repo.id] != nil {
            pendingRefresh.insert(repo.id)
            return
        }
        let task = Task { @MainActor [weak self, weak repo] in
            guard let self, let repo else { return }
            defer {
                self.refreshTasks.removeValue(forKey: repo.id)
                if self.pendingRefresh.remove(repo.id) != nil {
                    Task { @MainActor [weak self, weak repo] in
                        if let self, let repo { await self.refresh(repo) }
                    }
                }
            }
            await self.performRefresh(repo)
        }
        refreshTasks[repo.id] = task
        await task.value
    }

    public func refreshAll() async {
        for repo in repos where repo.isTrusted {
            await refresh(repo)
        }
    }

    private func performRefresh(_ repo: GitRepo) async {
        guard repo.isTrusted, repos.contains(where: { $0.id == repo.id }) else { return }
        repo.isRefreshing = true
        defer { repo.isRefreshing = false }

        let folders = await workspace.shellFolders()
        guard let exe = try? await coordinator.executable(pathFolders: folders) else { return }
        let root = repo.root
        let gitDir = repo.gitDir

        do {
            let fpBefore = GitDiscovery.indexFingerprint(gitDir: gitDir, headOID: nil)
            let (statusRes, wtRes) = try await coordinator.runRead {
                async let s = GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + [
                        "-C", root, "status", "--porcelain=v2", "-z", "--branch", "--untracked-files=all",
                    ],
                    readOnly: true)
                async let w = GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + ["-C", root, "worktree", "list", "--porcelain"],
                    readOnly: true)
                return try await (s, w)
            }
            guard repos.contains(where: { $0.id == repo.id }), repo.isTrusted else { return }
            if !statusRes.succeeded {
                if GitRunner.isOwnershipError(statusRes.stderrString) {
                    repo.trustState = .ownershipError(statusRes.stderrString)
                } else {
                    repo.lastError = statusRes.stderrString
                }
                return
            }
            if statusRes.stdoutTruncated {
                repo.lastError = "Git status output exceeded the 16 MiB safety limit."
                return
            }
            let fpCheckAfter = GitDiscovery.indexFingerprint(gitDir: gitDir, headOID: nil)
            if fpBefore != fpCheckAfter {
                // Index changed mid-status; schedule a clean retry rather than pairing stale status with a new fingerprint.
                pendingRefresh.insert(repo.id)
                return
            }
            let parsed = GitParsers.parsePorcelainV2(statusRes.stdout)
            let wtBranches = wtRes.succeeded
                ? GitParsers.parseWorktrees(wtRes.stdout, excludingRoot: root)
                : [:]
            let opState = GitDiscovery.detectOperationState(gitDir: gitDir)
            let fp = GitDiscovery.indexFingerprint(gitDir: gitDir, headOID: parsed.headOID)
            let prevFP = repo.indexRevision.indexFingerprint
            repo.apply(status: parsed, operationState: opState, worktreeBranches: wtBranches, indexFingerprint: fp)
            if prevFP != fp {
                await coordinator.invalidateBlobs(for: repo.id)
                await refreshStagedSnapshots(in: repo)
            }
        } catch {
            repo.lastError = error.localizedDescription
        }
    }

    /// Hooked from `Workspace.diskChanged` BEFORE `FileTree.visible` filters `.git` / ignored events.
    func diskChanged(_ paths: [String]?) {
        guard let paths else {
            // Dropped FSEvents batch: full rediscovery + status reconciliation.
            discover()
            return
        }
        var needsRediscover = false
        var affectedRepoIDs: Set<String> = []
        for raw in paths {
            let name = Paths.name(raw)
            if name == ".git" {
                needsRediscover = true
                break
            }
            let canon = Paths.canonical(raw) ?? raw
            for repo in repos where repo.isTrusted {
                if Paths.contains(repo.root, canon) || Paths.contains(repo.gitDir, canon)
                    || Paths.contains(repo.commonDir, canon)
                {
                    affectedRepoIDs.insert(repo.id)
                }
            }
        }
        if needsRediscover {
            discover()
            return
        }
        for id in affectedRepoIDs { scheduleDebouncedRefresh(repoID: id) }
    }

    private func scheduleDebouncedRefresh(repoID: String) {
        debounceTasks[repoID]?.cancel()
        debounceTasks[repoID] = Task { @MainActor [weak self] in
            try? await Task.sleep(for: .milliseconds(250))
            guard !Task.isCancelled, let self,
                let repo = self.repos.first(where: { $0.id == repoID })
            else { return }
            await self.refresh(repo)
        }
    }

    private func updateMetaWatcher() {
        var folders: Set<String> = []
        for repo in repos where repo.isTrusted {
            folders.insert(repo.gitDir)
            folders.insert(repo.commonDir)
        }
        let sorted = folders.sorted()
        guard sorted != watchedMetaFolders else { return }
        watchedMetaFolders = sorted
        metaWatcher = Watcher(sorted) { [weak self] changed in
            self?.metaChanged(changed)
        }
    }

    private func metaChanged(_ paths: [String]?) {
        guard let paths else {
            Task { await refreshAll() }
            return
        }
        var affected: Set<String> = []
        for raw in paths {
            let canon = Paths.canonical(raw) ?? raw
            for repo in repos where repo.isTrusted {
                if Paths.contains(repo.gitDir, canon) || Paths.contains(repo.commonDir, canon) {
                    affected.insert(repo.id)
                }
            }
        }
        for id in affected { scheduleDebouncedRefresh(repoID: id) }
    }

    // MARK: - Branches, History & Blobs

    public func loadBranches(for repo: GitRepo) async throws -> [GitBranch] {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        let exe = try await gitExecutable()
        let root = repo.root
        let res = try await coordinator.runRead {
            try await GitRunner.run(
                executable: exe,
                arguments: GitRunner.readOnlyFlags + [
                    "-C", root, "for-each-ref",
                    "--format=%(refname)%00%(refname:short)%00%(objectname:short)%00%(HEAD)%00%(upstream:short)",
                    "refs/heads", "refs/remotes",
                ],
                readOnly: true)
        }
        guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
        let branches = GitParsers.parseBranches(res.stdout, worktreeBranches: repo.worktreeBranches)
        repo.branches = branches
        return branches
    }

    public func loadMoreHistory(for repo: GitRepo, reset: Bool = false) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        if reset { repo.resetHistory() }
        let exe = try await gitExecutable()
        let root = repo.root

        // Resolve HEAD OID on first page load (if unborn, show empty history with no error).
        let startOID: String
        if let existing = repo.historyStartOID {
            startOID = existing
        } else {
            let headRes = try await coordinator.runRead {
                try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + ["-C", root, "rev-parse", "--verify", "HEAD"],
                    readOnly: true)
            }
            guard headRes.succeeded else {
                repo.history = []
                repo.hasMoreHistory = false
                return
            }
            startOID = headRes.stdoutString.trimmingCharacters(in: .whitespacesAndNewlines)
            repo.historyStartOID = startOID
        }

        let skip = repo.history.count
        let limit = Self.historyPageSize + 1
        let res = try await coordinator.runRead {
            try await GitRunner.run(
                executable: exe,
                arguments: GitRunner.readOnlyFlags + [
                    "-C", root, "log", startOID,
                    "--skip=\(skip)", "-n", "\(limit)", "-z",
                    "--format=%H%x00%h%x00%an%x00%at%x00%D%x00%s",
                ],
                readOnly: true)
        }
        guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
        let parsed = GitParsers.parseCommitLog(res.stdout)
        repo.hasMoreHistory = parsed.count > Self.historyPageSize
        let page = Array(parsed.prefix(Self.historyPageSize))
        repo.history.append(contentsOf: page)
    }

    public func loadCommitFiles(for repo: GitRepo, commitHash: String) async throws -> [GitCommitFile] {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        if let cached = repo.expandedCommitFiles[commitHash] { return cached }
        let exe = try await gitExecutable()
        let root = repo.root
        let res = try await coordinator.runRead {
            try await GitRunner.run(
                executable: exe,
                arguments: GitRunner.readOnlyFlags + [
                    "-C", root, "diff-tree", "--no-commit-id", "--name-status",
                    "-M", "-r", "-z", "--root", "-m", "--first-parent", commitHash,
                ],
                readOnly: true)
        }
        guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
        let files = GitParsers.parseCommitFiles(res.stdout)
        repo.recordExpandedCommit(commitHash, files: files)
        return files
    }

    /// Reads the index entry for `repoPath`. Returns `("", nil)` when absent from the index (never falls back to HEAD).
    public func readIndexBlob(in repo: GitRepo, repoPath: String) async throws -> (text: String, blobID: String?, isBinaryOrLarge: Bool) {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        let exe = try await gitExecutable()
        let root = repo.root
        let stageRes = try await coordinator.runRead {
            try await GitRunner.run(
                executable: exe,
                arguments: GitRunner.readOnlyFlags + ["-C", root, "ls-files", "--stage", "-z", "--", repoPath],
                readOnly: true)
        }
        guard stageRes.succeeded else { throw GitError.commandFailed(stageRes.stderrString) }
        let rawStage = String(decoding: stageRes.stdout, as: UTF8.self)
        guard !rawStage.isEmpty else {
            return ("", nil, false)
        }
        // Format: <mode> <object> <stage>\t<path>\0 — select stage 0 explicitly.
        let records = GitParsers.splitNUL(stageRes.stdout)
        var stageZeroBlobID: String?
        for rec in records where !rec.isEmpty {
            let tabParts = rec.split(separator: "\t", maxSplits: 1)
            guard let meta = tabParts.first else { continue }
            let fields = meta.split(separator: " ")
            if fields.count >= 3, fields[2] == "0" {
                stageZeroBlobID = String(fields[1])
                break
            }
        }
        guard let blobID = stageZeroBlobID else {
            return ("", nil, false)
        }
        // Read the immutable object ID directly so a concurrent index mutation cannot poison the cache.
        let (text, binary) = try await readBlobText(in: repo, spec: blobID, cacheKey: blobID)
        return (text, blobID, binary)
    }

    /// Reads a Git object spec (e.g. `HEAD:path`, `<hash>:path`) through the 16 MiB LRU cache.
    public func readBlobText(
        in repo: GitRepo, spec: String, cacheKey: String? = nil, allowMissing: Bool = false
    ) async throws -> (text: String, isBinaryOrLarge: Bool) {
        let key = cacheKey ?? spec
        if let cached = await coordinator.cachedBlob(repositoryID: repo.id, spec: key) {
            return decodeBlob(cached)
        }
        let exe = try await gitExecutable()
        let root = repo.root
        let res = try await coordinator.runRead {
            try await GitRunner.run(
                executable: exe,
                arguments: GitRunner.readOnlyFlags + ["-C", root, "show", spec],
                readOnly: true,
                maxBytes: Self.maxBlobTextBytes + 1)
        }
        if !res.succeeded {
            if allowMissing { return ("", false) }
            throw GitError.commandFailed(res.stderrString)
        }
        if res.stdout.count <= Self.maxBlobTextBytes {
            await coordinator.storeBlob(res.stdout, repositoryID: repo.id, spec: key)
        }
        return decodeBlob(res.stdout)
    }

    private func decodeBlob(_ data: Data) -> (text: String, isBinaryOrLarge: Bool) {
        if data.count > Self.maxBlobTextBytes { return ("", true) }
        if data.contains(0) { return ("", true) }
        let raw = String(decoding: data, as: UTF8.self)
        return (LineDiff.normalize(raw).normalized, false)
    }

    // MARK: - Snapshots (Staged, Deleted Working, Historical Commit)

    public func makeStagedSnapshot(repo: GitRepo, file: GitChangedFile) async throws -> GitSnapshot {
        let headPath = file.originalRepoPath ?? file.repoPath
        let headRes = try await readBlobText(in: repo, spec: "HEAD:\(headPath)", allowMissing: true)
        let indexRes = try await readIndexBlob(in: repo, repoPath: file.repoPath)
        let binary = headRes.isBinaryOrLarge || indexRes.isBinaryOrLarge
        return GitSnapshot(
            kind: .staged(
                repositoryID: repo.id, repoPath: file.repoPath,
                originalRepoPath: file.originalRepoPath,
                headOID: repo.indexRevision.headOID, indexBlobID: indexRes.blobID),
            title: "\(file.fileName) (Staged)",
            language: workspace.languages.language(of: file.repoPath),
            baseText: binary ? "" : headRes.text,
            modifiedText: binary ? "" : indexRes.text,
            isBinaryOrTooLarge: binary,
            placeholderMessage: binary ? "Binary or oversized file cannot be diffed." : nil)
    }

    public func makeDeletedWorkingSnapshot(repo: GitRepo, file: GitChangedFile) async throws -> GitSnapshot {
        let indexRes = try await readIndexBlob(in: repo, repoPath: file.repoPath)
        return GitSnapshot(
            kind: .deletedWorking(repositoryID: repo.id, repoPath: file.repoPath, indexBlobID: indexRes.blobID),
            title: "\(file.fileName) (Deleted)",
            language: workspace.languages.language(of: file.repoPath),
            baseText: indexRes.isBinaryOrLarge ? "" : indexRes.text,
            modifiedText: "",
            isBinaryOrTooLarge: indexRes.isBinaryOrLarge,
            placeholderMessage: indexRes.isBinaryOrLarge ? "Binary or oversized file cannot be diffed." : nil)
    }

    public func makeCommitSnapshot(repo: GitRepo, commit: GitCommit, file: GitCommitFile) async throws -> GitSnapshot {
        let parentPath = file.parentPath ?? file.repoPath
        let baseRes = try await readBlobText(in: repo, spec: "\(commit.hash)^1:\(parentPath)", allowMissing: true)
        let modRes = try await readBlobText(in: repo, spec: "\(commit.hash):\(file.repoPath)", allowMissing: true)
        let binary = baseRes.isBinaryOrLarge || modRes.isBinaryOrLarge
        return GitSnapshot(
            kind: .commit(
                repositoryID: repo.id, hash: commit.hash, shortHash: commit.shortHash,
                subject: commit.subject, repoPath: file.repoPath, parentPath: file.parentPath),
            title: "\(commit.shortHash): \(Paths.name(file.repoPath))",
            language: workspace.languages.language(of: file.repoPath),
            baseText: binary ? "" : baseRes.text,
            modifiedText: binary ? "" : modRes.text,
            isBinaryOrTooLarge: binary,
            placeholderMessage: binary ? "Binary or oversized file cannot be diffed." : nil)
    }

    private func refreshStagedSnapshots(in repo: GitRepo) async {
        for idx in workspace.snapshots.indices {
            guard case .staged(let rid, let rp, let orig, _, _) = workspace.snapshots[idx].kind,
                rid == repo.id
            else { continue }
            let dummy = GitChangedFile(
                repositoryID: rid, repoPath: rp, originalRepoPath: orig,
                section: .staged, kind: .modified)
            if let refreshed = try? await makeStagedSnapshot(repo: repo, file: dummy) {
                let id = workspace.snapshots[idx].id
                let updated = GitSnapshot(
                    id: id, kind: refreshed.kind, title: refreshed.title,
                    language: refreshed.language, baseText: refreshed.baseText,
                    modifiedText: refreshed.modifiedText, isBinaryOrTooLarge: refreshed.isBinaryOrTooLarge,
                    placeholderMessage: refreshed.placeholderMessage)
                workspace.snapshots[idx] = updated
                if workspace.selectedSnapshot?.id == id {
                    workspace.selectedSnapshot = updated
                }
            }
        }
    }

    func gitExecutable() async throws -> String {
        let folders = await workspace.shellFolders()
        return try await coordinator.executable(pathFolders: folders)
    }
}
