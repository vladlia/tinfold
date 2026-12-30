import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

@MainActor @Test func rootsDoNotOverlap() throws {
    let project = try Project(["a/b/c.txt": "", "ab/c.txt": ""])
    let workspace = try project.workspace("a")
    symlink(project.path("a/b"), project.path("link"))
    for (path, inner, outer) in [
        (project.path("a/b"), project.path("a/b"), project.path("a")),
        (project.path("link"), project.path("a/b"), project.path("a")),
        (project.folder, project.path("a"), project.folder),
        (project.path("A/B"), project.path("a/b"), project.path("a")),
    ] {
        let error = #expect(throws: Problem.self) { try workspace.addRoot(path) }
        #expect(error?.errorDescription == "\(inner) is inside \(outer). A workspace can't have both.")
    }
    try workspace.addRoot(project.path("a/"))
    try workspace.addRoot(project.path("ab"))
    #expect(workspace.roots == [project.path("a"), project.path("ab")])
}

@MainActor @Test func aFileIsOpenInOneWindow() async throws {
    let project = try Project(["a.txt": "one", "b.txt": ""])
    let first = try project.workspace(), second = try project.workspace()
    symlink(project.path("a.txt"), project.path("link.txt"))
    var shown: [Workspace] = []
    project.app.show = { shown.append($0) }
    let file = try await first.file(project.path("a.txt"))
    try await first.open(project.path("b.txt"))
    try await second.open(project.path("link.txt"))
    #expect(second.tabs.isEmpty)
    #expect(first.selected === file)
    #expect(shown.count == 1 && shown[0] === first)
}

@MainActor @Test func previewTabs() async throws {
    let project = try Project(["a.txt": "a", "b.txt": "b", "c.txt": "c", "d.txt": "d"])
    let workspace = try project.workspace()
    func names() -> [String] { workspace.tabs.map(\.name) }
    try await workspace.open(project.path("a.txt"), preview: true)
    try await workspace.open(project.path("b.txt"), preview: true)
    #expect(names() == ["b.txt"])
    // Editing keeps the tab.
    let edited = try #require(workspace.selected)
    workspace.type("x", in: edited)
    try await workspace.open(project.path("c.txt"), preview: true)
    #expect(names() == ["b.txt", "c.txt"])
    // So does opening the file for good.
    try await workspace.open(project.path("c.txt"))
    try await workspace.open(project.path("d.txt"), preview: true)
    #expect(names() == ["b.txt", "c.txt", "d.txt"] && workspace.preview?.name == "d.txt")
    // A reload is no edit.
    let preview = try #require(workspace.preview)
    workspace.edited(preview.buffer, reloaded: true)
    #expect(workspace.preview === preview)
    // Leaving a tab saves it.
    #expect(try project.read("b.txt") == "xb")
}

@MainActor @Test func aClosedTabReopensInPlace() async throws {
    let project = try Project(["a.txt": "one two"])
    let workspace = try project.workspace(), file = try await workspace.file(project.path("a.txt"))
    file.buffer.place = .init(line: 1, cursor: 4, scroll: 30)
    await workspace.close(file) { _ in .cancel }
    try await workspace.reopen()
    let place = try #require(workspace.selected?.buffer.place)
    #expect(place.cursor == 4 && place.scroll == 30)
    #expect(!workspace.canReopen)
}

@MainActor @Test func theTreeFollowsTheDisk() async throws {
    let project = try Project([
        ".gitignore": "*.log\n", ".git/config": "", "b.txt": "", "a.log": "", "sub/c.txt": "", "File 10": "",
        "File 9": "",
    ])
    let workspace = try project.workspace(), tree = try #require(workspace.trees.first)
    func names() -> [String] { tree.rows.dropFirst().map(\.name) }
    #expect(names() == ["sub", ".gitignore", "b.txt", "File 9", "File 10"])
    workspace.showsIgnored = true
    #expect(tree.rows.first { $0.name == "a.log" }?.isIgnored == true)
    workspace.showsIgnored = false
    tree.setExpanded(project.path("sub"), true)
    try project.write("sub/d.txt", "")
    try FileManager.default.removeItem(atPath: project.path("b.txt"))
    try project.write(".gitignore", "File*\n")
    try await wait("the tree changes") { names() == ["sub", "c.txt", "d.txt", ".gitignore", "a.log"] }
    try FileManager.default.removeItem(atPath: project.folder)
    try await wait("the root is gone") { tree.isMissing && tree.rows.count == 1 }
}

@MainActor @Test func changesToFilesKeepOpenEdits() async throws {
    let project = try Project(["sub/a.txt": "one", "sub/b.txt": "one"])
    project.app.settings.autoSaves = false
    let workspace = try project.workspace(), file = try await workspace.file(project.path("sub/a.txt"))
    let other = try await workspace.file(project.path("sub/b.txt"))
    workspace.type("x", in: file)
    try workspace.rename(project.path("sub"), to: "new")
    #expect(file.path == project.path("new/a.txt") && file.isEdited)
    try workspace.rename(project.path("new"), to: "New")
    try file.save()
    #expect(try project.read("New/a.txt") == "xone")
    #expect(throws: Problem.self) { try workspace.rename(project.path("New/a.txt"), to: "b.txt") }
    #expect(throws: Problem.self) { try workspace.rename(project.path("New/a.txt"), to: "../a.txt") }
    try await workspace.create("c.txt", in: project.path("New"), isFolder: false)
    #expect(workspace.selected?.path == project.path("New/c.txt"))
    await #expect(throws: Problem.self) {
        try await workspace.create("c.txt", in: project.path("New"), isFolder: true)
    }
    #expect(workspace.tabs.contains(other))
    try workspace.rename(project.path("New/a.txt"), to: "a.tin")
    #expect(file.buffer.language == "tinfold")
}

@MainActor @Test func aRenameReachesTheRootsOfOtherWindows() async throws {
    let project = try Project(["a/sub/x.txt": "", "a/sub/deep/y.txt": ""])
    let outer = try project.workspace("a"), inner = try project.workspace("a/sub")
    inner.trees[0].setExpanded(project.path("a/sub/deep"), true)
    try inner.saveWorkspace(as: project.path("a/w.tincode-workspace"))
    try outer.rename(project.path("a/sub"), to: "new")
    #expect(inner.roots == [project.path("a/new")])
    #expect(inner.trees[0].rows.map(\.name) == ["new", "deep", "y.txt", "x.txt"])
    try outer.rename(project.path("a/w.tincode-workspace"), to: "v.tincode-workspace")
    #expect(inner.file == project.path("a/v.tincode-workspace"))
    #expect(try project.read("a/v.tincode-workspace").contains("\"new\""))
}

@MainActor @Test func aTabKeepsItsPathAfterTheFileIsGone() async throws {
    let project = try Project(["a/x.txt": "one", "b/x.txt": "two"])
    let workspace = try project.workspace(), file = try await workspace.file(project.path("a/x.txt"))
    try FileManager.default.moveItem(atPath: project.path("a"), toPath: project.path("c"))
    // macOS can name only the folder.
    workspace.diskChanged([project.path("a")])
    try await wait("the tab is marked") { file.status == .missing }
    #expect(throws: Problem.self) { try workspace.rename(project.path("b"), to: "a") }
    await #expect(throws: Problem.self) { try await workspace.create("A", in: project.folder, isFolder: true) }
}

@MainActor @Test func aFileOpensInTheWindowOfItsFolder() async throws {
    let project = try Project(["a/x.txt": "", "b/y.txt": ""])
    let other = try project.workspace("b")
    try await project.app.open([project.path("a/x.txt"), project.path("a")])
    #expect(project.app.open.count == 2 && other.tabs.isEmpty)
    #expect(project.app.open.last?.tabs.map(\.name) == ["x.txt"])
}

@MainActor @Test func windowsComeBack() async throws {
    let project = try Project(["one/a.txt": "text", "one/sub/b.txt": "", "two/c.txt": ""])
    let workspace = try project.workspace("one")
    try workspace.addRoot(project.path("two"))
    try await workspace.open(project.path("one/a.txt"))
    try await workspace.open(project.path("two/c.txt"), preview: true)
    workspace.tabs[0].buffer.place = .init(line: 1, cursor: 2, scroll: 7)
    workspace.trees[0].setExpanded(project.path("one/sub"), true)
    workspace.frame = "{{1, 2}, {800, 600}}"
    workspace.sidebarWidth = 340
    let state = workspace.state
    project.app.save()

    let next = Workspaces(folder: project.stateFolder, settings: project.app.settings)
    next.restoreAll()
    #expect(next.open.map(\.state) == [state])
    // Closed workspaces come back from the menu, with their tabs.
    next.close(next.open[0])
    #expect(next.open.isEmpty && next.recent == [state])
    try await next.open([project.path("one"), project.path("two")])
    #expect(next.open.map(\.state) == [state])
    try await next.open([project.path("two")])
    #expect(next.open.count == 1, "An open folder brings its window forward")
}

@MainActor @Test func windowsWithoutFoldersComeBack() async throws {
    let project = try Project(["a.txt": "", "b.txt": ""])
    let first = project.app.add(), second = project.app.add()
    try await first.open(project.path("a.txt"))
    try await second.open(project.path("b.txt"))
    var shown: Workspace?
    project.app.show = { shown = $0 }
    project.app.front = second
    try await project.app.open([project.path("a.txt")])
    #expect(shown === first, "The window that has the file comes forward")
    project.app.save()

    let next = Workspaces(folder: project.stateFolder, settings: project.app.settings)
    next.restoreAll()
    #expect(next.open.map { $0.tabs.map(\.name) } == [["a.txt"], ["b.txt"]])
}

@MainActor @Test func twoTabsThatBecameOneFileOpenOnce() async throws {
    let project = try Project(["a.txt": "one", "b.txt": "two"])
    let workspace = try project.workspace()
    for name in ["a.txt", "b.txt"] { try await workspace.open(project.path(name)) }
    project.app.save()
    unlink(project.path("b.txt"))
    symlink(project.path("a.txt"), project.path("b.txt"))
    let next = Workspaces(folder: project.stateFolder, settings: project.app.settings)
    next.restoreAll()
    #expect(next.open.first?.tabs.map(\.name) == ["a.txt"])
}

@MainActor @Test func openingAWorkspaceFileDoesNotChangeIt() async throws {
    let text = #"{"folders": ["one", "two"]}"#
    let project = try Project(["x.tincode-workspace": text, "one/a.txt": "", "two/b.txt": ""])
    chmod(project.path("x.tincode-workspace"), 0o444)
    try await project.app.open([project.path("x.tincode-workspace")])
    project.app.close(try #require(project.app.open.first))
    try FileManager.default.removeItem(atPath: project.path("two"))
    chmod(project.path("x.tincode-workspace"), 0o644)
    try await project.app.open([project.path("x.tincode-workspace")])
    #expect(project.app.open.first?.trees.map(\.isMissing) == [false, true])
    #expect(try project.read("x.tincode-workspace") == text)
    project.app.save()

    // Another program changes the list while the app is closed.
    try FileManager.default.createDirectory(atPath: project.path("three"), withIntermediateDirectories: true)
    try project.write("x.tincode-workspace", #"{"folders": ["three"]}"#)
    let next = Workspaces(folder: project.stateFolder, settings: project.app.settings)
    next.restoreAll()
    let workspace = try #require(next.open.first)
    #expect(workspace.roots == [project.path("three")])
    // A file that is broken by now stays as it is.
    try project.write("x.tincode-workspace", "{ broken")
    #expect(throws: Problem.self) { try workspace.addRoot(project.path("one")) }
    #expect(try project.read("x.tincode-workspace") == "{ broken")
}

@MainActor @Test func workspaceFilesUseRelativePaths() async throws {
    let project = try Project(["code/a.txt": "", "notes/b.txt": "", "more/c.txt": ""])
    try project.write("code/x.tincode-workspace", #"{"folders": [".", "../notes"], "languages": {"tinfold": {"a": 1}}}"#)
    try await project.app.open([project.path("code/x.tincode-workspace")])
    let workspace = try #require(project.app.open.first)
    #expect(workspace.roots == [project.path("code"), project.path("notes")])
    try workspace.addRoot(project.path("more"))
    let saved = try #require(
        try JSONSerialization.jsonObject(with: Data(project.read("code/x.tincode-workspace").utf8)) as? [String: Any])
    #expect(saved["folders"] as? [String] == [".", "../notes", "../more"])
    #expect((saved["languages"] as? [String: [String: Int]])?["tinfold"] == ["a": 1])
}
