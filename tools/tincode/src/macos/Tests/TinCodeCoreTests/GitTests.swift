import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

@MainActor @Suite(.serialized) struct GitTests {
    // MARK: - Helpers

    private func makeTempDir() throws -> String {
        let dir = NSTemporaryDirectory() + "tincode-git-test-\(UUID().uuidString)"
        try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        return Paths.canonical(dir) ?? dir
    }

    @discardableResult
    private func git(_ args: [String], in dir: String) throws -> String {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/git")
        p.arguments = ["-C", dir] + args
        var env = ProcessInfo.processInfo.environment
        env["GIT_AUTHOR_NAME"] = "Test"
        env["GIT_AUTHOR_EMAIL"] = "test@example.com"
        env["GIT_COMMITTER_NAME"] = "Test"
        env["GIT_COMMITTER_EMAIL"] = "test@example.com"
        env["GIT_TERMINAL_PROMPT"] = "0"
        p.environment = env
        let out = Pipe()
        let err = Pipe()
        p.standardOutput = out
        p.standardError = err
        try p.run()
        p.waitUntilExit()
        let stdout = String(decoding: out.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        let stderr = String(decoding: err.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        guard p.terminationStatus == 0 else {
            throw NSError(domain: "GitTests", code: Int(p.terminationStatus), userInfo: [
                NSLocalizedDescriptionKey: "git \(args.joined(separator: " ")) failed: \(stderr)",
            ])
        }
        return stdout
    }

    private func initRepo(at dir: String, files: [String: String] = ["a.txt": "line1\nline2\nline3\n"]) throws {
        try git(["init", "-b", "main"], in: dir)
        for (name, content) in files {
            let path = Paths.join(dir, name)
            try FileManager.default.createDirectory(
                atPath: Paths.parent(path), withIntermediateDirectories: true)
            try content.write(toFile: path, atomically: true, encoding: .utf8)
        }
        try git(["add", "-A"], in: dir)
        try git(["commit", "-m", "initial"], in: dir)
    }

    private func makeAppAndWorkspace(root: String) async throws -> (Workspaces, Workspace, String) {
        let store = try makeTempDir()
        let app = Workspaces(folder: URL(fileURLWithPath: store), settings: Settings())
        try await app.open([root])
        let ws = try #require(app.open.first)
        return (app, ws, store)
    }

    private func waitUntil(_ label: String, timeout: Duration = .seconds(5), _ condition: () -> Bool) async throws {
        let deadline = ContinuousClock.now + timeout
        while !condition() {
            if ContinuousClock.now >= deadline {
                Issue.record("Timed out waiting for: \(label)")
                return
            }
            try await Task.sleep(for: .milliseconds(25))
        }
    }

    // MARK: - Discovery & Trust

    @Test func discoverFindsAncestorNestedAndWorktreeRepos() throws {
        let base = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: base) }

        let mainRepo = Paths.join(base, "main")
        let nestedRepo = Paths.join(mainRepo, "sub/nested")
        let worktreeDir = Paths.join(mainRepo, ".worktrees/wt1")
        try FileManager.default.createDirectory(atPath: nestedRepo, withIntermediateDirectories: true)
        try initRepo(at: mainRepo)
        try initRepo(at: nestedRepo, files: ["n.txt": "nested\n"])
        try git(["worktree", "add", "-b", "wt-branch", worktreeDir], in: mainRepo)

        // Subfolder workspace discovers ancestor repo with extendsOutsideWorkspace == true.
        let subFolder = Paths.join(mainRepo, "sub")
        let candidates = GitDiscovery.discover(workspaceRoots: [subFolder])
        #expect(candidates.contains(where: { $0.canonicalRoot == mainRepo && $0.extendsOutsideWorkspace }))
        #expect(candidates.contains(where: { $0.canonicalRoot == nestedRepo && !$0.extendsOutsideWorkspace }))

        // Root workspace discovers main, nested, and worktree inside .worktrees/.
        let allCandidates = GitDiscovery.discover(workspaceRoots: [mainRepo])
        let roots = Set(allCandidates.map(\.canonicalRoot))
        #expect(roots.contains(mainRepo))
        #expect(roots.contains(nestedRepo))
        #expect(roots.contains(Paths.canonical(worktreeDir) ?? worktreeDir))
    }

    @Test func trustGateBlocksGitExecutionUntilTrusted() async throws {
        let dir = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: dir) }
        try initRepo(at: dir)
        try "changed\n".write(toFile: Paths.join(dir, "a.txt"), atomically: true, encoding: .utf8)

        let (app, ws, store) = try await makeAppAndWorkspace(root: dir)
        defer {
            app.close(ws)
            try? FileManager.default.removeItem(atPath: store)
        }

        try await waitUntil("repo discovered") { !ws.git.repos.isEmpty }
        let repo = try #require(ws.git.repos.first)
        #expect(!repo.isTrusted)
        #expect(repo.files.isEmpty)
        #expect(ws.git.status(forCanonicalPath: Paths.join(dir, "a.txt")) == nil)

        // Mutations must refuse while untrusted.
        await #expect(throws: GitError.self) {
            try await ws.git.stageAll(in: repo)
        }

        // After trusting, status populates.
        await ws.git.setTrusted(true, for: repo)
        #expect(repo.isTrusted)
        #expect(repo.unstaged.count == 1)
        #expect(ws.git.status(forCanonicalPath: Paths.join(dir, "a.txt"))?.unstaged == .modified)
    }

    // MARK: - Porcelain v2, Metacharacters, Partially Staged & Discard

    @Test func porcelainAndPathspecMetacharactersAndDiscardPreserveStaged() async throws {
        let dir = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: dir) }
        try initRepo(at: dir, files: ["a*b.txt": "v0\n", "[c].txt": "c0\n"])

        let (app, ws, store) = try await makeAppAndWorkspace(root: dir)
        defer {
            app.close(ws)
            try? FileManager.default.removeItem(atPath: store)
        }
        try await waitUntil("repo discovered") { !ws.git.repos.isEmpty }
        let repo = try #require(ws.git.repos.first)
        await ws.git.setTrusted(true, for: repo)

        // Modify a*b.txt, stage v1, then write v2 to working tree.
        let starPath = Paths.join(dir, "a*b.txt")
        try "v1\n".write(toFile: starPath, atomically: true, encoding: .utf8)
        await ws.git.refresh(repo)
        let unstagedStar = try #require(repo.unstaged.first { $0.repoPath == "a*b.txt" })
        try await ws.git.stageFile(in: repo, file: unstagedStar)

        try "v2\n".write(toFile: starPath, atomically: true, encoding: .utf8)
        await ws.git.refresh(repo)
        #expect(repo.staged.contains { $0.repoPath == "a*b.txt" })
        let unstagedAgain = try #require(repo.unstaged.first { $0.repoPath == "a*b.txt" })

        // Discard unstaged changes: working tree must match staged v1, NOT HEAD v0.
        try await ws.git.discardFile(in: repo, file: unstagedAgain)
        let onDisk = try String(contentsOfFile: starPath, encoding: .utf8)
        #expect(onDisk == "v1\n")
        #expect(repo.staged.contains { $0.repoPath == "a*b.txt" })
        #expect(!repo.unstaged.contains { $0.repoPath == "a*b.txt" })
    }

    @Test func unstageRenameRestoresBothPaths() async throws {
        let dir = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: dir) }
        try initRepo(at: dir, files: ["old.txt": "hello\n"])
        try git(["mv", "old.txt", "new.txt"], in: dir)

        let (app, ws, store) = try await makeAppAndWorkspace(root: dir)
        defer {
            app.close(ws)
            try? FileManager.default.removeItem(atPath: store)
        }
        try await waitUntil("repo discovered") { !ws.git.repos.isEmpty }
        let repo = try #require(ws.git.repos.first)
        await ws.git.setTrusted(true, for: repo)

        let renamed = try #require(repo.staged.first { $0.repoPath == "new.txt" })
        #expect(renamed.kind == .renamed)
        #expect(renamed.originalRepoPath == "old.txt")

        try await ws.git.unstageFile(in: repo, file: renamed)
        #expect(repo.staged.isEmpty)
        #expect(repo.unstaged.contains { $0.repoPath == "old.txt" && $0.kind == .deleted })
        #expect(repo.untracked.contains { $0.repoPath == "new.txt" })
    }

    // MARK: - Commit Validation & History

    @Test func commitValidatesReviewedIndexAndLoadsHistory() async throws {
        let dir = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: dir) }
        try initRepo(at: dir)

        let (app, ws, store) = try await makeAppAndWorkspace(root: dir)
        defer {
            app.close(ws)
            try? FileManager.default.removeItem(atPath: store)
        }
        try await waitUntil("repo discovered") { !ws.git.repos.isEmpty }
        let repo = try #require(ws.git.repos.first)
        await ws.git.setTrusted(true, for: repo)

        let path = Paths.join(dir, "a.txt")
        try "line1\nupdated\nline3\n".write(toFile: path, atomically: true, encoding: .utf8)
        try await ws.git.stageAll(in: repo)
        let staleRev = repo.indexRevision

        // Mutate index externally before committing.
        try "extra\n".write(toFile: Paths.join(dir, "b.txt"), atomically: true, encoding: .utf8)
        try git(["add", "b.txt"], in: dir)
        await #expect(throws: GitError.self) {
            try await ws.git.commit(in: repo, message: "should fail", expectedRevision: staleRev)
        }

        // Refresh and commit with current revision.
        await ws.git.refresh(repo)
        try await ws.git.commit(in: repo, message: "feat: second commit", expectedRevision: repo.indexRevision)
        #expect(repo.staged.isEmpty)

        try await ws.git.loadMoreHistory(for: repo, reset: true)
        #expect(repo.history.count == 2)
        #expect(repo.history[0].subject == "feat: second commit")
        let files = try await ws.git.loadCommitFiles(for: repo, commitHash: repo.history[0].hash)
        #expect(files.map(\.repoPath).sorted() == ["a.txt", "b.txt"])
    }

    // MARK: - Branch Create & Switch Safety

    @Test func branchCreateAndSwitchValidateAndBlockOnMissingFile() async throws {
        let dir = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: dir) }
        try initRepo(at: dir)

        let (app, ws, store) = try await makeAppAndWorkspace(root: dir)
        defer {
            app.close(ws)
            try? FileManager.default.removeItem(atPath: store)
        }
        try await waitUntil("repo discovered") { !ws.git.repos.isEmpty }
        let repo = try #require(ws.git.repos.first)
        await ws.git.setTrusted(true, for: repo)

        // Invalid branch name rejected by check-ref-format --branch.
        await #expect(throws: GitError.self) {
            try await ws.git.createBranch(in: repo, named: "bad..name")
        }

        try await ws.git.createBranch(in: repo, named: "feature/test")
        #expect(repo.head == .branch(name: "feature/test"))

        let branches = try await ws.git.loadBranches(for: repo)
        let mainBranch = try #require(branches.first { $0.name == "main" && !$0.isRemote })
        try await ws.git.switchBranch(in: repo, to: mainBranch)
        #expect(repo.head == .branch(name: "main"))

        // Open a file, delete it on disk -> .missing blocks branch switch.
        let filePath = Paths.join(dir, "a.txt")
        try await ws.open(filePath, preview: false)
        let openFile = try #require(ws.selected)
        try FileManager.default.removeItem(atPath: filePath)
        await openFile.checkDisk()
        #expect(openFile.status == .missing)

        let featBranch = try #require(branches.first { $0.name == "feature/test" })
        await #expect(throws: GitError.self) {
            try await ws.git.switchBranch(in: repo, to: featBranch)
        }
    }

    // MARK: - Partial Hunk Staging & Unstaging

    @Test func partialHunkStageAndUnstageAndUntrackedRefusal() async throws {
        let dir = try makeTempDir()
        defer { try? FileManager.default.removeItem(atPath: dir) }
        let original = (1...20).map { "line \($0)" }.joined(separator: "\n") + "\n"
        try initRepo(at: dir, files: ["doc.txt": original])

        let (app, ws, store) = try await makeAppAndWorkspace(root: dir)
        defer {
            app.close(ws)
            try? FileManager.default.removeItem(atPath: store)
        }
        try await waitUntil("repo discovered") { !ws.git.repos.isEmpty }
        let repo = try #require(ws.git.repos.first)
        await ws.git.setTrusted(true, for: repo)

        let docPath = Paths.join(dir, "doc.txt")
        try await ws.open(docPath, preview: false)
        let openFile = try #require(ws.selected)
        var lines = (1...20).map { "line \($0)" }
        lines[1] = "line 2 EDITED"
        lines[17] = "line 18 EDITED"
        let modified = lines.joined(separator: "\n") + "\n"
        openFile.buffer.replace(with: modified)
        ws.edited(openFile.buffer, reloaded: false)
        try openFile.save()
        await ws.git.refresh(repo)

        let indexBlob = try await ws.git.readIndexBlob(in: repo, repoPath: "doc.txt")
        let hunks = try #require(LineDiff.diff(old: indexBlob.text, new: modified))
        #expect(hunks.count == 2)

        let rev = GitDiffRevision(
            repositoryID: repo.id, repoPath: "doc.txt",
            bufferID: openFile.id, bufferVersion: openFile.buffer.version,
            indexBlobID: indexBlob.blobID, headID: repo.indexRevision.headOID)

        // Stage ONLY the first hunk.
        try await ws.git.stageHunk(in: repo, repoPath: "doc.txt", hunk: hunks[0], revision: rev)
        let stagedAfter = try await ws.git.readIndexBlob(in: repo, repoPath: "doc.txt").text
        #expect(stagedAfter.contains("line 2 EDITED"))
        #expect(!stagedAfter.contains("line 18 EDITED"))

        // Unstage the first hunk back out of the index.
        let stagedHunks = try #require(LineDiff.diff(old: original, new: stagedAfter))
        #expect(stagedHunks.count == 1)
        let unstageRev = GitDiffRevision(
            repositoryID: repo.id, repoPath: "doc.txt",
            bufferID: openFile.id, bufferVersion: openFile.buffer.version,
            indexBlobID: try await ws.git.readIndexBlob(in: repo, repoPath: "doc.txt").blobID,
            headID: repo.indexRevision.headOID)
        try await ws.git.unstageHunk(in: repo, repoPath: "doc.txt", hunk: stagedHunks[0], revision: unstageRev)
        let stagedReverted = try await ws.git.readIndexBlob(in: repo, repoPath: "doc.txt").text
        #expect(stagedReverted == original)

        // Untracked file hunk staging must be refused.
        let untrackedPath = Paths.join(dir, "new.txt")
        try "brand new\n".write(toFile: untrackedPath, atomically: true, encoding: .utf8)
        try await ws.open(untrackedPath, preview: false)
        let newOpen = try #require(ws.selected)
        await ws.git.refresh(repo)
        let newHunks = try #require(LineDiff.diff(old: "", new: "brand new\n"))
        let newRev = GitDiffRevision(
            repositoryID: repo.id, repoPath: "new.txt",
            bufferID: newOpen.id, bufferVersion: newOpen.buffer.version,
            indexBlobID: nil, headID: repo.indexRevision.headOID)
        await #expect(throws: GitError.self) {
            try await ws.git.stageHunk(in: repo, repoPath: "new.txt", hunk: newHunks[0], revision: newRev)
        }
    }

    // MARK: - LineDiff & Blob LRU Cap

    @Test func lineDiffHandlesCRLFAndBOMAndSizeCap() {
        let crlfOld = "\u{FEFF}a\r\nb\r\nc\r\n"
        let lfNew = "a\nb\nc\n"
        #expect(LineDiff.diff(old: crlfOld, new: lfNew) == [])

        let edited = "a\nB\nc\n"
        let hunks = LineDiff.diff(old: crlfOld, new: edited)
        #expect(hunks?.count == 1)
        #expect(hunks?.first?.kind == .modified)
        #expect(hunks?.first?.newStart == 2)

        let huge = String(repeating: "x", count: LineDiff.maxLiveDiffBytes + 10)
        #expect(LineDiff.diff(old: huge, new: "y") == nil)
    }

    @Test func blobLRUCacheEvictsOverBudget() async {
        let coordinator = GitCoordinator()
        let chunk = Data(repeating: 65, count: 6 * 1024 * 1024) // 6 MiB each
        await coordinator.storeBlob(chunk, repositoryID: "r1", spec: "b1")
        await coordinator.storeBlob(chunk, repositoryID: "r1", spec: "b2")
        // Touch b1 so b2 becomes least-recently-used.
        _ = await coordinator.cachedBlob(repositoryID: "r1", spec: "b1")
        // Adding b3 (6 MiB) exceeds 16 MiB cap -> b2 must be evicted, b1 & b3 kept.
        await coordinator.storeBlob(chunk, repositoryID: "r1", spec: "b3")
        #expect(await coordinator.cachedBlob(repositoryID: "r1", spec: "b1") != nil)
        #expect(await coordinator.cachedBlob(repositoryID: "r1", spec: "b2") == nil)
        #expect(await coordinator.cachedBlob(repositoryID: "r1", spec: "b3") != nil)
    }
}
