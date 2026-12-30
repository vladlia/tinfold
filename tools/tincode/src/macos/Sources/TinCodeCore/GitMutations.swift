import EditorModels
import Foundation

/// Safe Git mutations serialized through `GitCoordinator`'s per-repo FIFO queue (Milestones D & F).
extension GitService {
    // MARK: - Whole-file Stage, Unstage, Discard

    public func stageFile(in repo: GitRepo, file: GitChangedFile) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        let fullPath = Paths.join(repo.root, file.repoPath)
        let openFile = workspace.tabs.first { (Paths.canonical($0.path) ?? $0.path) == (Paths.canonical(fullPath) ?? fullPath) }

        if file.kind == .deleted {
            // Stage deletion: NEVER call OpenFile.save() (which would recreate the deleted file).
            guard !FileManager.default.fileExists(atPath: fullPath) else {
                await refresh(repo)
                throw GitError.staleRevision("File exists on disk again; refresh before staging deletion.")
            }
        } else if let openFile, openFile.status != .missing, openFile.hasUnsavedText {
            if let editor = workspace.editor { _ = await editor.flush() }
            if openFile.status == .conflict {
                throw GitError.blocked("Resolve the conflict in \(openFile.name) before staging.")
            }
            try openFile.save()
        }

        let exe = try await gitExecutable()
        let root = repo.root
        let repoPath = file.repoPath
        let isDeletion = file.kind == .deleted
        do {
            try await coordinator.enqueueMutation(for: repo.id) {
                if isDeletion && FileManager.default.fileExists(atPath: Paths.join(root, repoPath)) {
                    throw GitError.staleRevision("File reappeared on disk before staging deletion.")
                }
                let res = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.mutationFlags + ["-C", root, "add", "--", repoPath],
                    readOnly: false, timeout: nil)
                guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
            }
            await coordinator.invalidateBlobs(for: repo.id)
            await refresh(repo)
        } catch {
            await refresh(repo)
            throw error
        }
    }

    public func stageAll(in repo: GitRepo) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        if let editor = workspace.editor { _ = await editor.flush() }
        for tab in workspace.tabs where Paths.contains(repo.root, tab.path) && tab.status != .missing && tab.hasUnsavedText {
            if tab.status == .conflict {
                throw GitError.blocked("Resolve the conflict in \(tab.name) before staging all.")
            }
            try tab.save()
        }
        let exe = try await gitExecutable()
        let root = repo.root
        try await coordinator.enqueueMutation(for: repo.id) {
            let res = try await GitRunner.run(
                executable: exe,
                arguments: GitRunner.mutationFlags + ["-C", root, "add", "-A"],
                readOnly: false, timeout: nil)
            guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
        }
        await coordinator.invalidateBlobs(for: repo.id)
        await refresh(repo)
    }

    public func unstageFile(in repo: GitRepo, file: GitChangedFile) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        let exe = try await gitExecutable()
        let root = repo.root
        let repoPath = file.repoPath
        let origPath = file.kind == .renamed ? file.originalRepoPath : nil
        let isUnborn = repo.indexRevision.headOID == nil
        try await coordinator.enqueueMutation(for: repo.id) {
            var paths = [repoPath]
            if let origPath, origPath != repoPath { paths.insert(origPath, at: 0) }
            let args: [String] = isUnborn
                ? GitRunner.mutationFlags + ["-C", root, "rm", "--cached", "--"] + paths
                : GitRunner.mutationFlags + ["-C", root, "restore", "--staged", "--"] + paths
            let res = try await GitRunner.run(executable: exe, arguments: args, readOnly: false, timeout: nil)
            guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
        }
        await coordinator.invalidateBlobs(for: repo.id)
        await refresh(repo)
    }

    /// Safe 7-step Discard File contract (§5.2).
    public func discardFile(in repo: GitRepo, file: GitChangedFile) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        let fullPath = Paths.join(repo.root, file.repoPath)
        var isDir: ObjCBool = false
        if FileManager.default.fileExists(atPath: fullPath, isDirectory: &isDir), isDir.boolValue {
            throw GitError.blocked("Cannot discard a directory.")
        }

        // 1. Flush pending editor edits.
        if let editor = workspace.editor { _ = await editor.flush() }

        let canon = Paths.canonical(fullPath) ?? fullPath
        let openFile = workspace.tabs.first { (Paths.canonical($0.path) ?? $0.path) == canon }
        let expectedBufferVersion = openFile?.buffer.version

        // 3. Suspend auto-save on the affected OpenFile while discarding.
        let prevAutoSave = openFile?.autoSaveSuspended ?? false
        openFile?.autoSaveSuspended = true
        defer { openFile?.autoSaveSuspended = prevAutoSave }

        let exe = try await gitExecutable()
        let root = repo.root
        let repoPath = file.repoPath
        let isUntracked = file.section == .untracked
        let isDeletion = file.kind == .deleted

        // 4. Execute inside per-repo FIFO queue, revalidating after the last suspension point.
        try await coordinator.enqueueMutation(for: repo.id) {
            var dirCheck: ObjCBool = false
            let exists = FileManager.default.fileExists(atPath: fullPath, isDirectory: &dirCheck)
            if exists && dirCheck.boolValue {
                throw GitError.blocked("Cannot discard a directory.")
            }
            if isDeletion && exists {
                throw GitError.staleRevision("File exists on disk again; refresh before restoring deletion.")
            }
            if isUntracked {
                guard exists else { return }
                try FileManager.default.trashItem(at: URL(fileURLWithPath: fullPath), resultingItemURL: nil)
            } else {
                let res = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.mutationFlags + ["-C", root, "restore", "--worktree", "--", repoPath],
                    readOnly: false, timeout: nil)
                guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
            }
        }

        // 5. Reconcile open buffer (preserving any concurrent edits if buffer version moved).
        if let openFile {
            if isUntracked {
                await openFile.checkDisk()
            } else if expectedBufferVersion == openFile.buffer.version {
                await openFile.reload()
            } else {
                await openFile.checkDisk()
            }
        }
        await coordinator.invalidateBlobs(for: repo.id)
        await refresh(repo)
    }

    // MARK: - Commit (Reviewed-Index Validation)

    public func commit(in repo: GitRepo, message: String, expectedRevision: GitIndexRevision) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        guard repo.operationState == .none else {
            throw GitError.blocked("Finish \(repo.operationState.label.lowercased()) before committing.")
        }
        guard repo.conflicted.isEmpty else {
            throw GitError.blocked("Resolve merge conflicts before committing.")
        }
        let trimmed = message.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { throw GitError.blocked("Commit message cannot be empty.") }
        guard !repo.staged.isEmpty else { throw GitError.blocked("Nothing is staged to commit.") }

        let exe = try await gitExecutable()
        let root = repo.root
        let gitDir = repo.gitDir
        let msgData = Data((trimmed + "\n").utf8)

        do {
            try await coordinator.enqueueMutation(for: repo.id) {
                // Revalidate reviewed (headOID, indexFingerprint) immediately before `git commit -F -`.
                let headRes = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + ["-C", root, "rev-parse", "--verify", "HEAD"],
                    readOnly: true)
                let curHead: String? = headRes.succeeded
                    ? headRes.stdoutString.trimmingCharacters(in: .whitespacesAndNewlines)
                    : nil
                let curFP = GitDiscovery.indexFingerprint(gitDir: gitDir, headOID: curHead)
                guard curHead == expectedRevision.headOID && curFP == expectedRevision.indexFingerprint else {
                    throw GitError.staleRevision("Staged changes updated externally. Review staged files and commit again.")
                }

                // Honor user's normal hooks on explicit commit.
                let res = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.mutationFlags + ["-C", root, "commit", "-F", "-"],
                    readOnly: false, stdinData: msgData, timeout: nil)
                guard res.succeeded else {
                    let msg = res.stderrString.isEmpty ? res.stdoutString : res.stderrString
                    throw GitError.commandFailed(msg)
                }
            }
            await coordinator.invalidateBlobs(for: repo.id)
            repo.resetHistory()
            await refresh(repo)
        } catch {
            await coordinator.invalidateBlobs(for: repo.id)
            await refresh(repo)
            throw error
        }
    }

    // MARK: - Branch Switching & Creation

    public func switchBranch(in repo: GitRepo, to branch: GitBranch) async throws {
        try await prepareForCheckout(in: repo)
        if let wt = branch.worktreePath {
            throw GitError.blocked("Branch \(branch.name) is checked out in worktree \(wt).")
        }
        let exe = try await gitExecutable()
        let root = repo.root
        let isRemote = branch.isRemote
        let targetName = branch.name
        let existingBranches = repo.branches

        do {
            try await coordinator.enqueueMutation(for: repo.id) {
                let args: [String]
                if isRemote {
                    // e.g. origin/feat -> local name `feat`
                    let localName = targetName.split(separator: "/", maxSplits: 1).last.map(String.init) ?? targetName
                    if let existing = existingBranches.first(where: { !$0.isRemote && $0.name == localName }) {
                        if existing.upstream != targetName {
                            throw GitError.blocked(
                                "Local branch '\(localName)' already exists with upstream '\(existing.upstream ?? "none")'.")
                        }
                        args = GitRunner.mutationFlags + ["-C", root, "switch", "--", localName]
                    } else {
                        args = GitRunner.mutationFlags + ["-C", root, "switch", "--track", "--", targetName]
                    }
                } else {
                    args = GitRunner.mutationFlags + ["-C", root, "switch", "--", targetName]
                }
                let res = try await GitRunner.run(executable: exe, arguments: args, readOnly: false, timeout: nil)
                guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
            }
            await reconcileAfterCheckout(in: repo)
        } catch {
            await reconcileAfterCheckout(in: repo)
            throw error
        }
    }

    public func createBranch(in repo: GitRepo, named rawName: String) async throws {
        let name = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !name.isEmpty else { throw GitError.blocked("Branch name cannot be empty.") }
        try await prepareForCheckout(in: repo)
        let exe = try await gitExecutable()
        let root = repo.root

        do {
            try await coordinator.enqueueMutation(for: repo.id) {
                let check = try await GitRunner.run(
                    executable: exe,
                    arguments: ["check-ref-format", "--branch", name],
                    readOnly: true)
                guard check.succeeded else {
                    throw GitError.blocked("'\(name)' is not a valid branch name.")
                }
                // Note: `-c` consumes `<name>` directly; do NOT insert `--` between `-c` and `<name>`.
                let res = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.mutationFlags + ["-C", root, "switch", "-c", name],
                    readOnly: false, timeout: nil)
                guard res.succeeded else { throw GitError.commandFailed(res.stderrString) }
            }
            await reconcileAfterCheckout(in: repo)
        } catch {
            await reconcileAfterCheckout(in: repo)
            throw error
        }
    }

    private func prepareForCheckout(in repo: GitRepo) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        guard repo.operationState == .none else {
            throw GitError.blocked("Finish \(repo.operationState.label.lowercased()) before switching branches.")
        }
        guard repo.conflicted.isEmpty else {
            throw GitError.blocked("Resolve merge conflicts before switching branches.")
        }
        if let editor = workspace.editor {
            guard await editor.flush() else {
                throw GitError.blocked("Editor did not finish flushing edits; branch switch aborted.")
            }
        }
        let repoTabs = workspace.tabs.filter { Paths.contains(repo.root, $0.path) }
        if let missing = repoTabs.first(where: { $0.status == .missing }) {
            throw GitError.blocked("Resolve deleted file \(missing.name) before switching branches.")
        }
        for tab in repoTabs where tab.hasUnsavedText {
            if tab.status == .conflict {
                throw GitError.blocked("Resolve the conflict in \(tab.name) before switching branches.")
            }
            try tab.save()
        }
    }

    private func reconcileAfterCheckout(in repo: GitRepo) async {
        await coordinator.invalidateBlobs(for: repo.id)
        repo.resetHistory()
        for tab in workspace.tabs where Paths.contains(repo.root, tab.path) {
            await tab.checkDisk()
        }
        await refresh(repo)
    }

    // MARK: - Partial Hunk Staging & Unstaging (Milestone F)

    public func stageHunk(in repo: GitRepo, repoPath: String, hunk: GitHunk, revision: GitDiffRevision) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        if repo.files[repoPath]?.unstaged == .untracked {
            throw GitError.blocked("Partial hunk staging is unavailable for untracked files. Stage the whole file instead.")
        }
        let fullPath = Paths.join(repo.root, repoPath)
        let canon = Paths.canonical(fullPath) ?? fullPath
        guard let openFile = workspace.tabs.first(where: { (Paths.canonical($0.path) ?? $0.path) == canon }),
            openFile.id == revision.bufferID,
            openFile.buffer.version == revision.bufferVersion
        else {
            throw GitError.staleRevision("Buffer changed since hunk was computed.")
        }

        if let editor = workspace.editor { _ = await editor.flush() }
        guard openFile.buffer.version == revision.bufferVersion else {
            throw GitError.staleRevision("Buffer changed while flushing edits.")
        }
        if openFile.hasUnsavedText {
            // Save without Format-on-Save so the hunk lines remain byte-identical.
            try openFile.save()
        }

        let exe = try await gitExecutable()
        let root = repo.root
        let expectedBlobID = revision.indexBlobID
        do {
            try await coordinator.enqueueMutation(for: repo.id) {
                let stageRes = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + ["-C", root, "ls-files", "--stage", "-z", "--", repoPath],
                    readOnly: true)
                let curBlob = String(decoding: stageRes.stdout, as: UTF8.self).split(separator: " ", maxSplits: 2)
                let curBlobID = curBlob.count >= 2 ? String(curBlob[1]) : nil
                guard curBlobID == expectedBlobID else {
                    throw GitError.staleRevision("Index changed before staging hunk.")
                }

                let diffRes = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + [
                        "-C", root, "diff", "--no-ext-diff", "--no-color", "-U3", "--", repoPath,
                    ],
                    readOnly: true)
                guard diffRes.succeeded else { throw GitError.commandFailed(diffRes.stderrString) }
                let parsed = GitParsers.parseUnifiedDiff(diffRes.stdoutString)
                let patch = try Self.selectSingleHunkPatch(from: parsed, matching: hunk)
                let apply = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.mutationFlags + ["-C", root, "apply", "--cached", "--unidiff-zero", "-"],
                    readOnly: false, stdinData: Data(patch.utf8), timeout: nil)
                guard apply.succeeded else { throw GitError.commandFailed(apply.stderrString) }
            }
            await coordinator.invalidateBlobs(for: repo.id)
            await refresh(repo)
        } catch {
            await coordinator.invalidateBlobs(for: repo.id)
            await refresh(repo)
            throw error
        }
    }

    public func unstageHunk(in repo: GitRepo, repoPath: String, hunk: GitHunk, revision: GitDiffRevision) async throws {
        guard repo.isTrusted else { throw GitError.untrusted("Repository is not trusted.") }
        let exe = try await gitExecutable()
        let root = repo.root
        let expectedBlobID = revision.indexBlobID
        do {
            try await coordinator.enqueueMutation(for: repo.id) {
                let stageRes = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + ["-C", root, "ls-files", "--stage", "-z", "--", repoPath],
                    readOnly: true)
                let curBlob = String(decoding: stageRes.stdout, as: UTF8.self).split(separator: " ", maxSplits: 2)
                let curBlobID = curBlob.count >= 2 ? String(curBlob[1]) : nil
                guard curBlobID == expectedBlobID else {
                    throw GitError.staleRevision("Index changed before unstaging hunk.")
                }

                let diffRes = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.readOnlyFlags + [
                        "-C", root, "diff", "--cached", "--no-ext-diff", "--no-color", "-U3", "--", repoPath,
                    ],
                    readOnly: true)
                guard diffRes.succeeded else { throw GitError.commandFailed(diffRes.stderrString) }
                let parsed = GitParsers.parseUnifiedDiff(diffRes.stdoutString)
                let patch = try Self.selectSingleHunkPatch(from: parsed, matching: hunk)
                let apply = try await GitRunner.run(
                    executable: exe,
                    arguments: GitRunner.mutationFlags + ["-C", root, "apply", "--cached", "--reverse", "--unidiff-zero", "-"],
                    readOnly: false, stdinData: Data(patch.utf8), timeout: nil)
                guard apply.succeeded else { throw GitError.commandFailed(apply.stderrString) }
            }
            await coordinator.invalidateBlobs(for: repo.id)
            await refresh(repo)
        } catch {
            await coordinator.invalidateBlobs(for: repo.id)
            await refresh(repo)
            throw error
        }
    }

    /// Requires exact 1-to-1 correspondence (ranges and line contents) with a single `-U3` hunk.
    nonisolated static func selectSingleHunkPatch(from diff: GitUnifiedDiff, matching hunk: GitHunk) throws -> String {
        let exact = diff.hunks.filter { u in
            u.changedOldStart == hunk.oldStart
                && u.changedOldCount == hunk.oldCount
                && u.changedNewStart == hunk.newStart
                && u.changedNewCount == hunk.newCount
                && u.oldLines == hunk.oldLines
                && u.newLines == hunk.newLines
        }
        if exact.count == 1, let matched = exact.first {
            if matched.changeGroupCount > 1 {
                throw GitError.ambiguousHunk(
                    "Adjacent edits share -U3 context; stage the whole file or open Full Diff instead.")
            }
            return diff.header + matched.rawText
        }
        let newEnd = hunk.newStart + max(hunk.newCount, 1) - 1
        let overlapping = diff.hunks.filter { u in
            let uEnd = u.changedNewStart + max(u.changedNewCount, 1) - 1
            return u.changedNewStart <= newEnd && hunk.newStart <= uEnd
        }
        if overlapping.contains(where: { $0.changeGroupCount > 1 }) {
            throw GitError.ambiguousHunk(
                "Adjacent edits share -U3 context; stage the whole file or open Full Diff instead.")
        }
        throw GitError.staleRevision("Could not match hunk in current Git diff.")
    }
}
