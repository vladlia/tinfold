import EditorModels
import Foundation
import TinCodeCore
import TinCodeKit

/// Git gutter, inline/full diff, snapshot tabs, and hunk staging wiring for `WindowModel`.
extension WindowModel {
    func snapshotBuffer(for snapshot: GitSnapshot) -> TextBuffer {
        if let existing = snapshotBuffers[snapshot.id] {
            if existing.text != snapshot.modifiedText {
                existing.replace(with: snapshot.modifiedText)
            }
            return existing
        }
        let buf = TextBuffer(text: snapshot.modifiedText, language: snapshot.language)
        snapshotBuffers[snapshot.id] = buf
        return buf
    }

    func closeSnapshot(_ snapshot: GitSnapshot) {
        snapshotBuffers.removeValue(forKey: snapshot.id)
        workspace.closeSnapshot(snapshot.id)
    }

    func stepAllTabs(_ offset: Int) {
        let tabs = workspace.allTabs
        guard tabs.count > 1 else { return }
        let currentIndex: Int?
        if let snap = workspace.selectedSnapshot {
            currentIndex = tabs.firstIndex {
                if case .snapshot(let s) = $0 { return s.id == snap.id }
                return false
            }
        } else if let file = workspace.selected {
            currentIndex = tabs.firstIndex {
                if case .file(let f) = $0 { return f === file }
                return false
            }
        } else {
            currentIndex = nil
        }
        guard let idx = currentIndex else { return }
        let next = (idx + offset + tabs.count) % tabs.count
        switch tabs[next] {
        case .file(let f): workspace.select(f)
        case .snapshot(let s): workspace.selectSnapshot(s)
        }
    }

    /// Recomputes gutter hunks (debounced 60ms) for the active working file against its cached index blob.
    func scheduleGitHunkUpdate(for file: OpenFile? = nil, immediate: Bool = false) {
        gitHunkTask?.cancel()
        let target = file ?? workspace.selected
        guard workspace.selectedSnapshot == nil, let target,
            let repo = workspace.git.repo(owning: target.path), repo.isTrusted,
            let repoPath = workspace.git.repoPath(of: target.path, in: repo)
        else {
            activeWorkingDiffBase = nil
            clearGitHunks()
            return
        }
        let path = target.path
        let fileID = target.id
        let bufferVersion = target.buffer.version
        let currentText = target.buffer.text
        let repoRefreshKey = "\(repo.id)|\(repo.indexRevision.headOID ?? "")|\(repo.indexRevision.indexFingerprint)"

        gitHunkTask = Task { @MainActor [weak self] in
            if !immediate {
                try? await Task.sleep(for: .milliseconds(60))
                guard !Task.isCancelled else { return }
            }
            guard let self else { return }

            let baseText: String
            let blobID: String?
            let isBinaryOrLarge: Bool
            if let cached = self.cachedIndexKey, cached.path == path, cached.revision == repoRefreshKey,
                let text = self.cachedIndexText
            {
                baseText = text
                blobID = self.cachedIndexBlobID
                isBinaryOrLarge = false
            } else {
                guard let loaded = try? await self.workspace.git.readIndexBlob(in: repo, repoPath: repoPath) else {
                    self.activeWorkingDiffBase = nil
                    self.clearGitHunks()
                    return
                }
                guard !Task.isCancelled else { return }
                baseText = loaded.text
                blobID = loaded.blobID
                isBinaryOrLarge = loaded.isBinaryOrLarge
                if !isBinaryOrLarge {
                    self.cachedIndexKey = (path, repoRefreshKey)
                    self.cachedIndexText = baseText
                    self.cachedIndexBlobID = blobID
                }
            }

            guard let active = self.workspace.selected, active.id == fileID,
                active.buffer.version == bufferVersion
            else { return }

            if isBinaryOrLarge || blobID == nil {
                self.activeWorkingDiffBase = nil
                self.workingDiffFiles.remove(fileID)
                self.clearGitHunks()
                return
            }

            self.activeWorkingDiffBase = baseText
            let worker = Task.detached(priority: .userInitiated) {
                LineDiff.diff(old: baseText, new: currentText) ?? []
            }
            let hunks = await withTaskCancellationHandler {
                await worker.value
            } onCancel: {
                worker.cancel()
            }
            guard !Task.isCancelled else { return }
            guard let stillActive = self.workspace.selected, stillActive.id == fileID,
                stillActive.buffer.version == bufferVersion
            else { return }

            self.gitHunks = hunks
            self.gitDiffRevision = GitDiffRevision(
                repositoryID: repo.id,
                repoPath: repoPath,
                bufferID: fileID,
                bufferVersion: bufferVersion,
                indexBlobID: blobID,
                headID: repo.indexRevision.headOID)
            self.gitHunksRevision += 1
        }
    }

    func clearGitHunks() {
        if !gitHunks.isEmpty || gitDiffRevision != nil {
            gitHunks = []
            gitDiffRevision = nil
            gitHunksRevision += 1
        }
    }

    func openWorkingDiff(for repo: GitRepo, file: GitChangedFile) async {
        if file.kind == .deleted {
            await attempt {
                let snap = try await workspace.git.makeDeletedWorkingSnapshot(repo: repo, file: file)
                workspace.openSnapshot(snap)
                pane = .editor
            }
            return
        }
        let fullPath = Paths.join(repo.root, file.repoPath)
        await attempt { try await workspace.open(fullPath, preview: false) }
        guard let openFile = workspace.selected,
            (Paths.canonical(openFile.path) ?? openFile.path) == (Paths.canonical(fullPath) ?? fullPath)
        else { return }
        workingDiffFiles.insert(openFile.id)
        scheduleGitHunkUpdate(for: openFile, immediate: true)
        pane = .editor
    }

    func openStagedDiff(for repo: GitRepo, file: GitChangedFile) async {
        await attempt {
            let snap = try await workspace.git.makeStagedSnapshot(repo: repo, file: file)
            workspace.openSnapshot(snap)
            pane = .editor
        }
    }

    func openCommitDiff(for repo: GitRepo, commit: GitCommit, file: GitCommitFile) async {
        await attempt {
            let snap = try await workspace.git.makeCommitSnapshot(repo: repo, commit: commit, file: file)
            workspace.openSnapshot(snap)
            pane = .editor
        }
    }

    func exitWorkingDiff(for file: OpenFile) {
        workingDiffFiles.remove(file.id)
    }

    func openFullDiff() {
        guard let file = workspace.selected else { return }
        workingDiffFiles.insert(file.id)
        scheduleGitHunkUpdate(for: file, immediate: true)
    }

    func stageGitHunk(id: String, revision: GitDiffRevision) {
        guard let repo = workspace.git.repos.first(where: { $0.id == revision.repositoryID }),
            let hunk = gitHunks.first(where: { $0.id == id })
        else { return }
        Task {
            await attempt {
                try await workspace.git.stageHunk(in: repo, repoPath: revision.repoPath, hunk: hunk, revision: revision)
            }
            scheduleGitHunkUpdate(immediate: true)
        }
    }

    func unstageGitHunk(id: String, revision: GitDiffRevision) {
        guard let repo = workspace.git.repos.first(where: { $0.id == revision.repositoryID }),
            let hunk = gitHunks.first(where: { $0.id == id })
        else { return }
        Task {
            await attempt {
                try await workspace.git.unstageHunk(in: repo, repoPath: revision.repoPath, hunk: hunk, revision: revision)
            }
            scheduleGitHunkUpdate(immediate: true)
        }
    }
}
