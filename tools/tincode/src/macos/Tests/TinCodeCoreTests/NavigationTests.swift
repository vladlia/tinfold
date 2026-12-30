import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

@MainActor struct HistoryTests {
    private func place(_ path: String, _ line: Int) -> History.Place {
        .init(path: path, position: .init(line: line, character: 0))
    }

    @Test func onlyFarMovesAndJumpsAreNewPlaces() {
        var history = History()
        for (path, line, isJump) in [("a", 0, false), ("a", 5, false), ("a", 40, false), ("b", 0, false), ("b", 2, true)] {
            history.visit(place(path, line), isJump: isJump)
        }
        #expect(history.places == [place("a", 5), place("a", 40), place("b", 0), place("b", 2)])
        #expect(history.go(-1) == place("b", 0) && history.go(-1) == place("a", 40))
        // The editor reports the place that it went to.
        history.visit(place("a", 40))
        #expect(history.canGoForward && history.go(1) == place("b", 0))
        history.visit(place("c", 0))
        #expect(!history.canGoForward && history.places.count == 4)
        for line in 0..<300 { history.visit(place("a", line * 20)) }
        #expect(history.places.count == 100)
    }

    @Test func backPassesOverFilesThatAreGone() async throws {
        let project = try Project(["a": "a", "b": "b", "c": "c"]), workspace = try project.workspace()
        for name in ["a", "b", "c"] { try await workspace.open(project.path(name), preview: true, at: start) }
        try FileManager.default.removeItem(atPath: project.path("b"))
        try workspace.rename(project.path("a"), to: "d")
        try await workspace.go(-1)
        #expect(workspace.selected?.name == "d" && workspace.tabs.count == 1)
        try await workspace.go(1)
        #expect(workspace.selected?.name == "c" && !workspace.canGoForward)
    }
}

private let files = [
    "a.rs": "fn one() {}\none();", "b.rs": "mod m {\n    fn two() {\n        é🦊(); one();\n    }\n}", "c.rs": "one(); one();",
]
private let renamed = files.mapValues { $0.replacingOccurrences(of: "one", with: "uno") }
private let name = EditorPosition(line: 1, character: 1)

/// Something else happens while it makes an edit.
@MainActor private final class ClosingEditor: TextEditing {
    let meanwhile: () async -> Void
    init(meanwhile: @escaping () async -> Void) { self.meanwhile = meanwhile }

    func flush() async -> Bool { true }
    func replace(_ buffer: TextBuffer, with text: String) async -> Bool { false }
    func apply(_ edits: [EditorEdit], to buffer: TextBuffer) async -> Bool {
        await meanwhile()
        return buffer.apply(edits)
    }
    func move(to position: EditorPosition, height: Double?, in buffer: TextBuffer) {}
    func setLanguage(_ language: String, of buffer: TextBuffer) {}
}

@MainActor struct EditTests {
    @Test func aRenameChangesOpenAndClosedFiles() async throws {
        let trial = try Trial(files)
        let (file, _) = try await trial.open()
        let hidden = try await trial.workspace.file(trial.project.path("b.rs"))
        trial.project.app.settings.autoSaves = false
        trial.workspace.type("one ", in: hidden)
        let plan = try await trial.workspace.renaming("one", in: file, at: name, to: "uno")
        #expect(plan.files.map(\.matches.count) == [2, 2, 2] && plan.files[0].matches[1].line == "one();")
        #expect(try trial.project.read("c.rs") == files["c.rs"], "Nothing changes before the reader agrees")
        try await trial.workspace.apply(plan)
        #expect(file.buffer.text == renamed["a.rs"] && file.isEdited)
        #expect(hidden.buffer.text == "uno " + (renamed["b.rs"] ?? ""))
        #expect(try trial.project.read("a.rs") == files["a.rs"], "An open file changes in the editor")
        #expect(try trial.project.read("c.rs") == renamed["c.rs"])
        await trial.end()
    }

    enum Change: CaseIterable { case tab, disk, tabOnDisk, opened, closed }

    @Test(arguments: Change.allCases) func anOldPreviewChangesNothing(change: Change) async throws {
        let trial = try Trial(files)
        let (file, _) = try await trial.open()
        trial.project.app.settings.autoSaves = false
        let plan = try await trial.workspace.renaming("one", in: file, at: name, to: "uno")
        var expected = files
        switch change {
        case .tab: trial.workspace.type("x", in: file)
        case .disk:
            expected["c.rs"] = "one()"
            try trial.project.write("c.rs", "one()")
        case .tabOnDisk:
            expected["a.rs"] = "one()"
            try trial.project.write("a.rs", "one()")
        case .opened: _ = try await trial.workspace.file(trial.project.path("c.rs"))
        case .closed: await trial.workspace.close(file) { _ in .discard }
        }
        await #expect(throws: EditPlan.Stale.self) { try await trial.workspace.apply(plan) }
        for (name, text) in expected { #expect(try trial.project.read(name) == text) }
        #expect(file.buffer.text == (change == .tab ? "x" : "") + (files["a.rs"] ?? ""))
        await trial.end()
    }

    @Test func aNewPreviewNeedsTheNameAndNoConflict() async throws {
        let trial = try Trial(files)
        let (file, _) = try await trial.open()
        trial.project.app.settings.autoSaves = false
        try trial.project.write("a.rs", "\n" + (files["a.rs"] ?? ""))
        await #expect(throws: EditPlan.Moved.self) {
            try await trial.workspace.renaming("one", in: file, at: name, to: "uno")
        }
        trial.workspace.type("\n", in: file)
        try trial.project.write("a.rs", "one()")
        await #expect(throws: Problem.self) {
            try await trial.workspace.renaming("one", in: file, at: .init(line: 2, character: 3), to: "uno")
        }
        #expect(file.status == .conflict)
        await trial.end()
    }

    @Test func aTabThatClosesMeanwhileIsNotChanged() async throws {
        let trial = try Trial(files)
        let (file, _) = try await trial.open()
        let hidden = try await trial.workspace.file(trial.project.path("b.rs"))
        trial.project.app.settings.autoSaves = false
        let plan = try await trial.workspace.renaming("one", in: file, at: name, to: "uno")
        let editor = ClosingEditor { await trial.workspace.close(hidden) { _ in .discard } }
        file.editor = editor
        do {
            try await trial.workspace.apply(plan)
            Issue.record("A tab is gone")
        } catch let failure as EditPlan.Failure {
            #expect(failure.unchanged == [hidden.path])
        }
        #expect(hidden.buffer.text == files["b.rs"])
        #expect(try trial.project.read("b.rs") == files["b.rs"])
        await trial.end()
    }

    @Test func aFailureNamesTheFiles() async throws {
        let trial = try Trial(["a.rs": "fn one() {}", "b.rs": "one", "locked/c.rs": "one"])
        let (file, _) = try await trial.open()
        let plan = try await trial.workspace.renaming("one", in: file, at: .init(line: 0, character: 4), to: "uno")
        chmod(trial.project.path("locked"), 0o555)
        defer { chmod(trial.project.path("locked"), 0o755) }
        do {
            try await trial.workspace.apply(plan)
            Issue.record("The folder is locked")
        } catch let failure as EditPlan.Failure {
            #expect(failure.changed == [trial.project.path("b.rs")])
            #expect(failure.unchanged == [file.path, trial.project.path("locked/c.rs")])
        }
        #expect(file.buffer.text == "fn one() {}")
        #expect(try trial.project.read("b.rs") == "uno" && trial.project.read("locked/c.rs") == "one")
        await trial.end()
    }

    @Test func editsThatCannotAllHappenAreRefused() async throws {
        let range = EditorRange(start: .init(line: 9, character: 0), end: .init(line: 9, character: 1))
        let far: [String: Any] = ["range": range.message, "newText": "x"]
        let root = try Project(files)
        let uri = Paths.uri(root.path("c.rs"))
        for edit in [
            ["documentChanges": [["kind": "delete", "uri": uri]]], ["changes": [uri: [far]]], ["changes": [uri: ["broken"]]],
            ["changes": ["file:///nowhere/x.rs": [far]]],
        ] as [[String: Any]] {
            let trial = try Trial(files, ["edit": edit])
            let (file, _) = try await trial.open()
            await #expect(throws: Problem.self) { try await trial.workspace.renaming("one", in: file, at: name, to: "uno") }
            await trial.end()
        }
        #expect(try root.read("c.rs") == files["c.rs"])
        // The version of a text says whether the edits are for it. The first one is 0.
        for version in [0, 7] {
            let trial = try Trial(files, ["version": version])
            let (file, _) = try await trial.open()
            let plan = try? await trial.workspace.renaming("one", in: file, at: name, to: "uno")
            #expect(plan?.files.count == (version == 0 ? 3 : nil))
            await trial.end()
        }
        // The server says why itself.
        let trial = try Trial(files, ["errors": ["textDocument/rename": "The name is taken."]])
        let (file, _) = try await trial.open()
        await #expect(throws: Problem("The name is taken.")) {
            try await trial.workspace.renaming("one", in: file, at: name, to: "uno")
        }
        await trial.end()
    }

    /// The server of this window doesn't know the text in the other one.
    @Test func unsavedTextInAnotherWindowStopsARename() async throws {
        let trial = try Trial(files)
        let (file, _) = try await trial.open()
        trial.project.app.settings.autoSaves = false
        let other = trial.project.app.add(), hidden = try await other.file(trial.project.path("c.rs"))
        other.type("x", in: hidden)
        await #expect(throws: Problem.self) { try await trial.workspace.renaming("one", in: file, at: name, to: "uno") }
        try hidden.save()
        let plan = try await trial.workspace.renaming("one", in: file, at: name, to: "uno")
        #expect(plan.files.map(\.matches.count) == [2, 1, 1], "xone is another name")
        await trial.end()
    }

    @Test func actionsFixTheProblemsOnTheLine() async throws {
        let trial = try Trial(["a.rs": "ok bad\nbad", "b.rs": "x"])
        let (file, server) = try await trial.open()
        try await wait("the report") { server.reports[file.path]?.diagnostics.count == 2 }
        let actions = await server.actions(in: file, at: start)
        #expect(actions.map(\.title) == ["Remove Bad word", "Later"], "The best one is first, and commands are left out")
        let plan = try await trial.workspace.effect(of: actions[0], in: file)
        try await trial.workspace.apply(plan)
        #expect(file.buffer.text == "ok \nbad")
        #expect(try await trial.workspace.effect(of: actions[1], in: file).files.count == 2, "The server makes it late")
        await trial.end()
    }
}

@MainActor struct SearchTests {
    @Test func referencesHaveTheirLines() async throws {
        let trial = try Trial(files, ["progress": ["textDocument/references"], "delay": ["textDocument/references": 0.2]])
        let (file, server) = try await trial.open()
        async let found = server.references(in: file, at: name)
        try await wait("progress") { server.progress == "Looking 40%" }
        let matches = await trial.workspace.matches(of: try await found)
        #expect(server.progress == nil)
        #expect(matches.map(\.path) == ["a.rs", "b.rs", "c.rs"].map(trial.project.path))
        #expect(matches[1].matches.map(\.line) == ["é🦊(); one();"])
        #expect(matches[1].matches[0].range.start == .init(line: 2, character: 15), "In UTF-16 code units")
        await trial.end()
    }

    @Test func aSearchCanBeStopped() async throws {
        let trial = try Trial(files, ["hang": ["textDocument/references"]])
        let (file, server) = try await trial.open()
        let search = Task { try await server.references(in: file, at: name) }
        try await wait("the question") { !trial.messages("textDocument/references").isEmpty }
        search.cancel()
        await #expect(throws: CancellationError.self) { try await search.value }
        try await wait("the cancellation") { trial.messages("$/cancelRequest").count == 1 }
        await trial.end()
    }

    @Test func symbolsComeFromOneFileOrAll() async throws {
        let trial = try Trial(files)
        let (file, server) = try await trial.open()
        #expect(await server.symbols(in: file).map(\.name) == ["one"])
        let found = await server.symbols(matching: "")
        #expect(found.map(\.name) == ["one", "m", "two"] && found[2].start == .init(line: 1, character: 7))
        let tree: [String: Any] = [
            "name": "T", "kind": 23, "range": EditorRange(start: start, end: name).message,
            "children": [["name": "f", "kind": 6, "range": EditorRange(start: start, end: name).message] as [String: Any]],
        ]
        let nested = CodeSymbol.list([tree], in: "a")
        #expect(nested.map(\.depth) == [0, 1] && nested[1].container == "T")
        // A server can list the last one first.
        let late: [String: Any] = ["name": "late", "range": EditorRange(start: name, end: name).message]
        #expect(CodeSymbol.list([late, tree], in: "a").map(\.name) == ["T", "f", "late"])
        await trial.end()
    }
}

@MainActor struct PeekTests {
    /// Without a request of its own for sources.
    @Test func thePeekShowsTheSmallestSymbolAround() async throws {
        let library = try Project(["lib.rs": "mod m {\n    fn far() {\n        x\n    }\n}"])
        for hasSymbols in [true, false] {
            let trial = try Trial(
                ["a.rs": "two(); far();", "b.rs": files["b.rs"] ?? ""], ["capabilities": ["documentSymbolProvider": hasSymbols]])
            let (file, server) = try await trial.open()
            let found = try #require(await trial.workspace.source(in: file, at: start, definition: false))
            #expect(found.file.path == trial.project.path("b.rs") && trial.workspace.tabs.count == 1)
            #expect(found.source.cursor == .init(line: 1, character: 7))
            if hasSymbols {
                #expect(found.source.name == "two" && found.source.start == .init(line: 1, character: 0))
                #expect(found.source.code == "    fn two() {\n        é🦊(); one();\n    }")
            } else {
                #expect(found.source.name == "b.rs" && found.source.code == files["b.rs"])
            }
            // The server knows the file until the end of the peek, also one outside the root.
            let far = try trial.workspace.peek(library.path("lib.rs"), from: server)
            #expect(await server.hover(in: far, at: start)?.contents == far.buffer.text)
            trial.workspace.endPeek()
            try await wait("the server forgets them") { trial.messages("textDocument/didClose").count == 2 }
            #expect(await server.hover(in: far, at: start) == nil)
            await trial.end()
        }
    }

    @Test func aCommandNeedsTheCapability() {
        #expect(Capabilities(["capabilities": ["hoverProvider": true]]).features == [.hover])
        let all = Capabilities([
            "capabilities": ["experimental": ["sourceRequest": "x/source"], "semanticTokensProvider": ["legend": ["tokenTypes": ["a"]]]]
        ])
        #expect(all.sourceRequest == "x/source")
        #expect(all.features == [.source, .peek], "Tokens of a whole file aren't among them")
    }
}
