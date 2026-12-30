import AppKit
import EditorModels
import Foundation
import Testing
import WebKit

@testable import TinCodeApp
@testable import TinCodeCore
@testable import TinCodeKit

@MainActor @Suite(.serialized) struct GitAppTests {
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
        p.standardOutput = out
        p.standardError = Pipe()
        try p.run()
        p.waitUntilExit()
        guard p.terminationStatus == 0 else {
            throw NSError(domain: "GitAppTests", code: Int(p.terminationStatus))
        }
        return String(decoding: out.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
    }

    @Test func gitGutterAndUnifiedDiffPreserveUndoHistory() async throws {
        try await withTrial(["a.txt": "one\ntwo\nthree\n"]) { trial in
            try git(["init", "-b", "main"], in: trial.folder)
            try git(["add", "-A"], in: trial.folder)
            try git(["commit", "-m", "init"], in: trial.folder)

            trial.workspace.git.discover()
            try await wait("repo discovered") { !trial.workspace.git.repos.isEmpty }
            let repo = try #require(trial.workspace.git.repos.first)
            await trial.workspace.git.setTrusted(true, for: repo)

            let file = try await trial.open("a.txt")
            try await trial.type("edited-")
            trial.model.scheduleGitHunkUpdate(for: file, immediate: true)

            try await wait("git gutter marker appears") {
                (try? await trial.read("document.querySelectorAll('.cm-git-bar').length")) != "0"
            }

            // Toggle inline hunk widget (verifies CM6 block decoration renders via StateField without RangeError).
            trial.model.perform(.toggleInlineDiff)
            try await wait("inline hunk widget appears") {
                (try? await trial.read("!!document.querySelector('.tm-git-inline')")) == "true"
            }
            trial.model.perform(.toggleInlineDiff)
            try await wait("inline hunk widget closes") {
                (try? await trial.read("!!document.querySelector('.tm-git-inline')")) == "false"
            }

            // Enter Working Diff mode, verify unified merge view renders, then exit and verify undo still works.
            trial.model.openFullDiff()
            try await wait("unified diff renders") {
                (try? await trial.read("!!document.querySelector('.cm-deletedChunk')")) == "true"
            }
            trial.model.exitWorkingDiff(for: file)
            try await wait("unified diff exits") {
                (try? await trial.read("!!document.querySelector('.cm-deletedChunk')")) == "false"
            }

            try trial.menu("undo:")
            try await wait("undo restores original text") { file.buffer.text == "one\ntwo\nthree\n" }
        }
    }

    @Test func commitShortcutSwallowsRunCurrentWhenCommitFieldFocused() async throws {
        try await withTrial(["a.txt": "hello\n"]) { trial in
            _ = try await trial.open("a.txt")
            var commitTriggered = false
            trial.model.commitFieldFocused = true
            trial.model.onCommitShortcut = { commitTriggered = true }

            let event = try #require(NSEvent.keyEvent(
                with: .keyDown, location: .zero, modifierFlags: .command,
                timestamp: 0, windowNumber: 0, context: nil,
                characters: "\r", charactersIgnoringModifiers: "\r",
                isARepeat: false, keyCode: 36))
            let handled = trial.window.window?.performKeyEquivalent(with: event) ?? false
            #expect(handled)
            #expect(commitTriggered)
            #expect(!trial.workspace.runner.isRunning)

            // Even when commit action is disabled (nil), ⌘↩ must still be swallowed and never runCurrent.
            trial.model.onCommitShortcut = nil
            let handledDisabled = trial.window.window?.performKeyEquivalent(with: event) ?? false
            #expect(handledDisabled)
            #expect(!trial.workspace.runner.isRunning)
        }
    }

    @Test func snapshotTabsOpenAndCloseWithoutPollutingOpenFiles() async throws {
        try await withTrial(["a.txt": "hello\n"]) { trial in
            _ = try await trial.open("a.txt")
            let snap = GitSnapshot(
                kind: .commit(
                    repositoryID: "r1", hash: "abc1234", shortHash: "abc1234",
                    subject: "init", repoPath: "a.txt", parentPath: nil),
                title: "abc1234: a.txt",
                language: "plaintext",
                baseText: "old\n",
                modifiedText: "hello\n",
                isBinaryOrTooLarge: false,
                placeholderMessage: nil)
            trial.workspace.openSnapshot(snap)
            #expect(trial.workspace.tabs.count == 1)
            #expect(trial.workspace.allTabs.count == 2)
            #expect(trial.workspace.selectedSnapshot?.id == snap.id)

            trial.model.perform(.closeTab)
            try await wait("snapshot closes") { trial.workspace.selectedSnapshot == nil }
            #expect(trial.workspace.snapshots.isEmpty)
            #expect(trial.workspace.tabs.count == 1)
        }
    }
}
