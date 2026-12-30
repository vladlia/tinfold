import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

/// The disk change table of the spec.
@MainActor @Suite struct DiskChanges {
    @Test func withoutEditsTheTextIsReloaded() async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        file.buffer.place = .init(line: 1, cursor: 2, scroll: 5)
        try project.write("a.txt", "two")
        try await wait("the notice arrives") { file.buffer.text == "two" }
        #expect(!file.isEdited && file.status == .normal && file.buffer.place.cursor == 2)
        workspace.type("x", in: file)
        try await wait("auto-save goes on") { !file.isEdited }
        #expect(try project.read("a.txt") == "xtwo")
    }

    @Test(arguments: [true, false]) func withEditsTheReaderChooses(keepsMine: Bool) async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        project.app.settings.autoSaves = false
        workspace.type("mine ", in: file)
        try project.write("a.txt", "theirs")
        try await wait("the conflict shows") { file.status == .conflict }
        project.app.settings.autoSaves = true
        workspace.type("still ", in: file)
        try await Task.sleep(for: .milliseconds(150))
        #expect(try project.read("a.txt") == "theirs", "Auto-save waits")
        #expect(throws: Problem.self) { try file.save() }
        if keepsMine { try file.keepMine() } else { await file.reload() }
        #expect(file.status == .normal && !file.isEdited)
        let text = keepsMine ? "still mine one" : "theirs"
        #expect(file.buffer.text == text)
        #expect(try project.read("a.txt") == text)
    }

    @Test func aDeletedFileKeepsItsTab() async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        try FileManager.default.removeItem(atPath: project.path("a.txt"))
        try await wait("the tab is marked") { file.status == .missing }
        workspace.type("x", in: file)
        try await Task.sleep(for: .milliseconds(150))
        #expect(!FileManager.default.fileExists(atPath: project.path("a.txt")), "Auto-save doesn't create it")
        try file.save()
        #expect(try project.read("a.txt") == "xone")
        #expect(file.status == .normal && !file.hasUnsavedText)
    }

    /// The notice from macOS can come after the save.
    @Test func aSaveLooksAtTheDiskFirst() async throws {
        let project = try Project(["a.txt": "one"])
        let file = try OpenFile(path: project.path("a.txt"), settings: project.app.settings)
        try project.write("a.txt", "theirs")
        #expect(file.buffer.apply(TextBuffer.Edit(["version": 0, "edits": [[0, 0, "x", [0, 0, 0, 0]]]])!))
        file.textChanged()
        #expect(throws: Problem.self) { try file.save() }
        #expect(file.status == .conflict)
        #expect(try project.read("a.txt") == "theirs")
    }

    /// Another program can save while the new text is on its way to the disk.
    @Test func aChangeDuringASaveStopsIt() throws {
        let project = try Project(["a.txt": "one"])
        let path = project.path("a.txt"), file = try TextFile(path: path)
        let version = try TextFile.write("mine", file.format, to: path) {
            try? project.write("a.txt", "theirs")
            return TextFile.Stamp(path) == file.version.stamp
        }
        #expect(version == nil)
        #expect(try project.read("a.txt") == "theirs")
        #expect(try FileManager.default.contentsOfDirectory(atPath: project.folder) == ["a.txt"])
    }

    @Test func touchingAFileIsNoChange() async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        project.app.settings.autoSaves = false
        workspace.type("x", in: file)
        try project.write("a.txt", "one")
        await file.checkDisk()
        #expect(file.status == .normal && file.isEdited)
    }
}

@MainActor @Test func aFailedSaveKeepsTheTextAndSaysWhy() async throws {
    let project = try Project(["a.txt": "one", "folder/b.txt": "one"])
    let workspace = try project.workspace()
    // A file that is locked, and a folder that takes no new files.
    for (name, locked, mode) in [("a.txt", "a.txt", 0o444), ("folder/b.txt", "folder", 0o555)] as [(String, String, mode_t)] {
        let file = try await workspace.file(project.path(name))
        chmod(project.path(locked), mode)
        workspace.type("x", in: file)
        try await wait("the failure shows") { file.failure != nil }
        #expect(file.isEdited && file.buffer.text == "xone")
        #expect(try project.read(name) == "one")
        chmod(project.path(locked), 0o755)
        try file.save()
        #expect(file.failure == nil && !file.isEdited)
        #expect(try project.read(name) == "xone")
    }
}

@MainActor @Suite struct Closing {
    @Test func autoSaveSavesWithoutAQuestion() async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        workspace.type("x", in: file)
        await workspace.close(file) { _ in
            Issue.record("No question is needed")
            return .cancel
        }
        #expect(workspace.tabs.isEmpty)
        #expect(try project.read("a.txt") == "xone")
    }

    @Test(arguments: [CloseAnswer.save, .discard, .cancel]) func otherwiseItAsks(answer: CloseAnswer) async throws {
        let project = try Project(["a.txt": "one"])
        project.app.settings.autoSaves = false
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        workspace.type("x", in: file)
        await workspace.close(file) { _ in answer }
        #expect(workspace.tabs.isEmpty == (answer != .cancel))
        #expect(try project.read("a.txt") == (answer == .save ? "xone" : "one"))
        #expect(answer != .cancel || file.isEdited)
    }

    /// It can't be saved, so there is nothing to ask.
    @Test func aDeletedReadOnlyFileClosesWithoutAQuestion() async throws {
        let project = try Project()
        try project.write("latin.txt", Data([0x63, 0x61, 0x66, 0xE9]))
        let workspace = try project.workspace(), file = try await workspace.file(project.path("latin.txt"))
        try FileManager.default.removeItem(atPath: file.path)
        await file.checkDisk()
        #expect(file.status == .missing)
        await workspace.close(file) { _ in
            Issue.record("No question is needed")
            return .cancel
        }
        #expect(workspace.tabs.isEmpty)
    }

    @Test func quittingLooksAgainAtTheFirstWindow() async throws {
        let project = try Project(["a.txt": "one", "b.txt": "one"])
        project.app.settings.autoSaves = false
        let first = try project.workspace(), second = try project.workspace()
        let a = try await first.file(project.path("a.txt")), b = try await second.file(project.path("b.txt"))
        first.type("x", in: a)
        second.type("x", in: b)
        var asked: [String] = []
        let canQuit = await project.app.canQuit { file in
            asked.append(file.name)
            // The reader edits the first window while the second one asks.
            if file === b { first.type("y", in: a) }
            return .discard
        }
        #expect(canQuit && asked == ["a.txt", "b.txt", "a.txt"])
    }

    /// The page can have edits that never arrived.
    @Test func aPageThatHangsIsAReasonToAsk() async throws {
        let project = try Project(["a.txt": "one", "b.txt": ""])
        let workspace = try project.workspace(), page = StuckPage()
        workspace.editor = page
        try await workspace.open(project.path("a.txt"), preview: true)
        let file = try #require(workspace.selected)
        try await workspace.open(project.path("b.txt"), preview: true)
        #expect(workspace.tabs.count == 2, "The old preview stays")
        await #expect(throws: Problem.self) { try await workspace.trash(file.path) }
        var questions = 0
        await workspace.close(file) { _ in
            questions += 1
            return .cancel
        }
        #expect(questions == 1 && workspace.tabs.contains(file))
        page.answers = true
        await workspace.close(file) { _ in
            Issue.record("No question is needed")
            return .cancel
        }
        #expect(!workspace.tabs.contains(file))
    }

    @Test func anEditThatArrivesAfterATabSwitchIsSavedAtOnce() async throws {
        let project = try Project(["a.txt": "one", "b.txt": ""])
        project.app.settings.saveDelay = .seconds(60)
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        try await workspace.open(project.path("b.txt"))
        workspace.type("x", in: file)
        #expect(try project.read("a.txt") == "xone")
    }

    @Test func aFailedSaveKeepsTheTab() async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        workspace.type("x", in: file)
        chmod(project.path("a.txt"), 0o444)
        var questions = 0
        await workspace.close(file) { _ in
            questions += 1
            return .save
        }
        #expect(questions == 1 && workspace.tabs == [file] && file.failure != nil)
    }

    @Test func aConflictAsksAndSavingKeepsMine() async throws {
        let project = try Project(["a.txt": "one"])
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        workspace.type("x", in: file)
        try project.write("a.txt", "theirs")
        await workspace.close(file) { asked in
            #expect(asked.status == .conflict)
            return .save
        }
        #expect(workspace.tabs.isEmpty)
        #expect(try project.read("a.txt") == "xone")
    }

    /// "Save" means something else once there is a conflict.
    @Test func aConflictDuringTheQuestionAsksAgain() async throws {
        let project = try Project(["a.txt": "one"])
        project.app.settings.autoSaves = false
        let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
        workspace.type("x", in: file)
        var seen: [OpenFile.Status] = []
        await workspace.close(file) { asked in
            seen.append(asked.status)
            guard seen.count == 1 else { return .cancel }
            try? project.write("a.txt", "theirs")
            await asked.checkDisk()
            return .save
        }
        #expect(seen == [.normal, .conflict])
        #expect(try project.read("a.txt") == "theirs")
    }

    @Test func aReadOnlyTextIsNeverWritten() async throws {
        let project = try Project()
        try project.write("wide.txt", "hé".data(using: .utf16)!)
        let workspace = try project.workspace(), file = try await workspace.file(project.path("wide.txt"))
        try project.write("wide.txt", Data([1, 0, 2]))
        await file.checkDisk()
        #expect(file.status == .conflict && file.failure != nil)
        try file.keepMine()
        #expect(try Data(contentsOf: URL(fileURLWithPath: file.path)) == Data([1, 0, 2]))
    }

    /// Closing a window or quitting asks about every file before it drops one.
    @Test func cancellingLaterKeepsWhatWasDiscarded() async throws {
        let project = try Project(["a.txt": "one", "b.txt": "one"])
        project.app.settings.autoSaves = false
        let workspace = try project.workspace()
        for name in ["a.txt", "b.txt"] { workspace.type("x", in: try await workspace.file(project.path(name))) }
        var answers: [CloseAnswer] = [.discard, .cancel]
        #expect(await !workspace.canClose { _ in answers.removeFirst() })
        #expect(workspace.tabs.count == 2 && workspace.tabs.allSatisfy(\.isEdited))
    }
}

@MainActor private final class StuckPage: TextEditing {
    func apply(_ edits: [EditorEdit], to buffer: TextBuffer) async -> Bool { false }
    func move(to position: EditorPosition, height: Double?, in buffer: TextBuffer) {}
    var answers = false
    func flush() async -> Bool { answers }
    func replace(_ buffer: TextBuffer, with text: String) async -> Bool { false }
    func setLanguage(_ language: String, of buffer: TextBuffer) {}
}
