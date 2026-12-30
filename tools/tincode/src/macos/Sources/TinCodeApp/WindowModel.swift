import AppKit
import EditorModels
import Foundation
import TinCodeCore
import TinCodeKit

/// What a window shows: a workspace, and where the focus is.
@MainActor @Observable final class WindowModel {
    enum Pane { case files, editor, problems, uses, output }
    enum SidebarTab { case files, git }
    /// What can be below the editor.
    enum Drawer { case problems, uses, output }
    /// What is above the window until the reader is done with it.
    enum Sheet: Identifiable {
        case peek(SourceBrowser)
        case edit(EditReview)
        case shortcuts
        case runConfig
        case settings

        var id: String {
            switch self {
            case .peek(let browser): "peek-\(ObjectIdentifier(browser))"
            case .edit(let review): "edit-\(ObjectIdentifier(review))"
            case .shortcuts: "shortcuts"
            case .runConfig: "runConfig"
            case .settings: "settings"
            }
        }
    }
    /// A name that the reader is typing in the tree.
    enum Naming: Equatable {
        case rename(String)
        case create(in: String, isFolder: Bool)
    }

    let workspace: Workspace
    let settings: Settings
    let editor = EditorCommands()
    var pane = Pane.files
    var sidebarTab = SidebarTab.files
    var showingBranchSwitcher = false
    var commitFieldFocused = false
    @ObservationIgnored var onCommitShortcut: (() -> Void)?
    var workingDiffFiles: Set<UUID> = []
    var gitHunks: [GitHunk] = []
    var gitHunksRevision = 0
    var gitDiffRevision: GitDiffRevision?
    var activeWorkingDiffBase: String?
    @ObservationIgnored var snapshotBuffers: [UUID: TextBuffer] = [:]
    @ObservationIgnored var gitHunkTask: Task<Void, Never>?
    @ObservationIgnored var cachedIndexKey: (path: String, revision: String)?
    @ObservationIgnored var cachedIndexText: String?
    @ObservationIgnored var cachedIndexBlobID: String?
    /// The selected path in the tree.
    var treeSelection: String?
    var naming: Naming?
    var drawer: Drawer?
    /// The search in the drawer.
    var uses: UseSearch?
    var showingPalette = false
    var picker: PickerModel?
    var sheet: Sheet? { didSet { if sheet == nil { workspace.endPeek() } } }
    /// The place of the cursor.
    var place = TextBuffer.Place()
    /// The text that `place` is in.
    @ObservationIgnored var lastFile: UUID?
    /// The mode of Vim, such as `insert`.
    var vimMode: String?
    /// Why the last action failed.
    var problem: String?
    /// Asks what to do with a file that can't be saved by itself.
    @ObservationIgnored var ask: (OpenFile) async -> CloseAnswer = { _ in .cancel }
    /// Serializes Vim `:w` / `:q` / `:wq` operations so save-then-close never races.
    @ObservationIgnored private var fileActionQueue: Task<Void, Never>?
    /// Tracks an in-flight pre-run sequence (resolve/save/trust) so ⌘R or window close cancels it cleanly.
    @ObservationIgnored private var pendingLaunch: Task<Void, Never>?
    @ObservationIgnored private var launchToken = UUID()

    /// On screen while no file is open, so that the page is ready for the first one.
    @ObservationIgnored let emptyBuffer = TextBuffer(text: "", language: "plaintext")

    init(workspace: Workspace, settings: Settings) {
        self.workspace = workspace
        self.settings = settings
        workspace.editor = editor
        if workspace.selected != nil { pane = .editor }
        treeSelection = workspace.selected?.path ?? workspace.roots.first
    }

    /// Runs an action and shows why it failed.
    func attempt(_ action: () throws -> Void) {
        do {
            try action()
            problem = nil
        } catch { problem = error.localizedDescription }
    }

    func attempt(_ action: () async throws -> Void) async {
        do {
            try await action()
            problem = nil
        } catch { problem = error.localizedDescription }
    }

    // MARK: - Commands

    /// The active working file, or nil when a read-only Git snapshot tab is shown.
    var activeFile: OpenFile? { workspace.selectedSnapshot == nil ? workspace.selected : nil }

    /// Nil if the command can't run now, or if the app runs it.
    func action(for command: AppCommand) -> (() async -> Void)? {
        let file = activeFile
        if sheet != nil { return nil }
        if command.feature != nil, obstacle(to: command) != nil { return nil }
        switch command {
        case .openFolder, .newWindow, .vim, .keystrokes, .zoomIn, .zoomOut, .resetZoom: return nil
        case .newFile, .newFolder:
            return selectedFolder.map { folder in { [self] in startCreating(in: folder, command == .newFolder) } }
        case .rename: return changeablePath.map { path in { [self] in naming = .rename(path) } }
        case .trash: return changeablePath.map { path in { [self] in await trash(path) } }
        case .reveal: return (pane == .files ? treeSelection ?? file?.path : file?.path).map { path in { Self.reveal(path) } }
        case .save: return savableFile.map { file in { [self] in _ = await save(file) } }
        case .closeTab:
            if let snapshot = workspace.selectedSnapshot {
                return { [self] in closeSnapshot(snapshot) }
            }
            return file.map { file in { [self] in await close(file) } }
        case .reopenTab:
            return workspace.canReopen ? { [self] in await attempt { try await workspace.reopen() } } : nil
        case .keepTab: return workspace.preview.map { file in { [self] in workspace.keep(file) } }
        case .find: return file.map { _ in { [self] in editor.press("f") } }
        case .findInFiles: return workspace.trees.isEmpty ? nil : { [self] in showFindInFiles() }
        case .comment: return file.map { _ in { [self] in editor.press("/") } }
        case .nextError: return activeDiagnostics.isEmpty ? nil : { [self] in editor.jumpToDiagnostic(next: true) }
        case .previousError: return activeDiagnostics.isEmpty ? nil : { [self] in editor.jumpToDiagnostic(next: false) }
        case .nextGitChange:
            return gitHunks.isEmpty ? nil : { [self] in editor.jumpToGitChange(next: true) }
        case .previousGitChange:
            return gitHunks.isEmpty ? nil : { [self] in editor.jumpToGitChange(next: false) }
        case .toggleInlineDiff:
            return gitHunks.isEmpty ? nil : { [self] in editor.toggleInlineDiff() }
        case .errorTip: return activeDiagnostics.isEmpty ? nil : { [self] in editor.toggleErrorTooltip() }
        case .functions: return { [self] in editor.showExpressionFunctions() }
        case .typeFunctions: return { [self] in editor.showTypeFunctions() }
        case .typeInfo: return { [self] in editor.showTypeInfo() }
        case .complete: return { [self] in editor.complete() }
        case .signature: return { [self] in editor.showSignature() }
        case .format: return savableFile.map { file in { [self] in await format(file) } }
        case .renameSymbol: return savableFile.map { file in { [self] in await renameSymbol(in: file) } }
        case .quickFix: return savableFile.map { file in { [self] in await showActions(in: file) } }
        case .run: return workspace.trees.isEmpty ? nil : { [self] in await runOrStop() }
        case .runCurrent: return file.map { file in { [self] in await runCurrent(file) } }
        case .runConfig: return workspace.trees.isEmpty ? nil : { [self] in sheet = .runConfig }
        case .palette:
            return naming == nil ? { [self] in
                picker?.stop()
                picker = nil
                if showingPalette { dismissPalette() } else { showingPalette = true }
            } : nil
        case .quickOpen: return workspace.trees.isEmpty ? nil : { [self] in showQuickOpen() }
        case .back: return workspace.canGoBack ? { [self] in await jump { try await workspace.go(-1) } } : nil
        case .forward: return workspace.canGoForward ? { [self] in await jump { try await workspace.go(1) } } : nil
        case .definition: return { [self] in editor.findSource(definition: true) }
        case .typeDefinition: return file.map { file in { [self] in await showTypeDefinition(in: file) } }
        case .peek: return { [self] in editor.findSource(definition: false) }
        case .references: return file.map { file in { [self] in await findReferences(in: file) } }
        case .symbols: return file.map { file in { [self] in showSymbols(of: file) } }
        case .workspaceSymbols: return { [self] in showWorkspaceSymbols() }
        case .switchBranch:
            return workspace.git.repos.isEmpty ? nil : { [self] in showingBranchSwitcher.toggle() }
        case .problems: return { [self] in toggleProblems() }
        case .output: return { [self] in toggleOutput() }
        case .files: return { [self] in sidebarTab = .files; pane = .files }
        case .git: return { [self] in sidebarTab = .git; pane = .files }
        case .editor:
            return (file != nil || workspace.selectedSnapshot != nil) ? { [self] in focusEditor() } : nil
        case .showIgnored: return { [self] in workspace.showsIgnored.toggle() }
        case .shortcutGuide: return { [self] in sheet = .shortcuts }
        case .settings: return { [self] in sheet = .settings }
        case .nextTab: return workspace.allTabs.count > 1 ? { [self] in stepAllTabs(1) } : nil
        case .previousTab: return workspace.allTabs.count > 1 ? { [self] in stepAllTabs(-1) } : nil
        }
    }

    /// Why the server can't do what a command needs.
    func obstacle(to command: AppCommand) -> String? {
        guard let feature = command.feature else { return nil }
        if feature == .workspaceSymbols {
            return workspace.languages.servers.contains { $0.can(feature) } ? nil : "No language server here can do that."
        }
        guard let file = workspace.selected else { return "No file is open." }
        switch workspace.languages.status(of: file) {
        case .unavailable(let reason): return reason
        case .choosing: return "The language server hasn't started yet."
        case .server(let server):
            if server.can(feature) { return nil }
            return server.state == .ready ? "This language server can't do that." : "The language server isn't ready."
        }
    }

    func perform(_ command: AppCommand) { if let action = action(for: command) { Task { await action() } } }

    // MARK: - Files

    /// Where a new file goes.
    private var selectedFolder: String? {
        treeSelection.flatMap(workspace.row).map { $0.isFolder ? $0.path : Paths.parent($0.path) }
            ?? workspace.roots.first
    }

    /// The selection, while the reader works in the tree and can see it. A root can't be renamed or deleted.
    private var changeablePath: String? {
        guard pane == .files, let path = treeSelection, !workspace.roots.contains(path) else { return nil }
        return workspace.row(path)?.path
    }

    var savableFile: OpenFile? {
        activeFile.flatMap { $0.readOnly == nil && $0.status != .conflict ? $0 : nil }
    }

    private func startCreating(in folder: String, _ isFolder: Bool) {
        workspace.tree(of: folder)?.setExpanded(folder, true)
        pane = .files
        naming = .create(in: folder, isFolder: isFolder)
    }

    private static func reveal(_ path: String) {
        NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: path)])
    }

    /// Serializes file actions (such as Vim `:w`, `:q`, `:wq`) on the main actor.
    func enqueueFileAction(_ body: @escaping @MainActor () async -> Void) {
        let previous = fileActionQueue
        fileActionQueue = Task {
            await previous?.value
            await body()
        }
    }

    /// Saves `file`, returning true only when the save succeeded without error.
    @discardableResult
    func save(_ file: OpenFile) async -> Bool {
        guard await editor.flush() else { return false }
        if settings.formatsOnSave, workspace.languages.server(of: file)?.can(.formatting) == true {
            // A server that is slow or fails must not stop the save.
            try? await workspace.format(file, limit: .seconds(2))
        }
        // The reader can close the tab meanwhile, and discard its text.
        guard workspace.tabs.contains(where: { $0 === file }) else { return false }
        do {
            try file.save()
            return !file.hasUnsavedText
        } catch {
            return false
        }
    }

    /// Saves and closes `file` only if saving succeeded and no newer unsaved edits arrived.
    func saveAndClose(_ file: OpenFile) async {
        guard file.readOnly == nil, file.status != .conflict else {
            problem = "Can't save \(file.name)."
            return
        }
        guard await save(file), workspace.tabs.contains(where: { $0 === file }), !file.hasUnsavedText else { return }
        await close(file)
    }

    // MARK: - Run

    private func toggleOutput() {
        if drawer == .output, pane == .output { return closeDrawer() }
        drawer = .output
        pane = .output
    }

    func cancelPendingLaunch() {
        launchToken = UUID()
        pendingLaunch?.cancel()
        pendingLaunch = nil
    }

    func runOrStop() async {
        if workspace.runner.isRunning {
            workspace.runner.stop()
            return
        }
        if pendingLaunch != nil {
            cancelPendingLaunch()
            return
        }
        let token = UUID()
        launchToken = token
        let task = Task { @MainActor [weak self] in
            guard let self else { return }
            defer { if self.launchToken == token { self.pendingLaunch = nil } }
            guard let target = await self.workspace.resolveRunTarget() else {
                if !Task.isCancelled, self.launchToken == token { self.sheet = .runConfig }
                return
            }
            guard !Task.isCancelled, self.launchToken == token else { return }
            await self.launch(target, token: token)
        }
        pendingLaunch = task
        await task.value
    }

    func runCurrent(_ file: OpenFile) async {
        if workspace.runner.isRunning {
            workspace.runner.stop()
            return
        }
        cancelPendingLaunch()
        let token = UUID()
        launchToken = token
        let task = Task { @MainActor [weak self] in
            guard let self else { return }
            defer { if self.launchToken == token { self.pendingLaunch = nil } }
            guard await self.editor.flush() else {
                if !Task.isCancelled, self.launchToken == token {
                    self.problem = "The editor didn't answer; run aborted."
                }
                return
            }
            guard !Task.isCancelled, self.launchToken == token else { return }
            guard let target = await self.workspace.resolveRunCurrentTarget(for: file) else {
                if !Task.isCancelled, self.launchToken == token { self.sheet = .runConfig }
                return
            }
            guard !Task.isCancelled, self.launchToken == token else { return }
            await self.launch(target, token: token, extraDirtyFile: file)
        }
        pendingLaunch = task
        await task.value
    }

    func saveRunConfiguration(_ config: RunConfiguration, andRun: Bool) async {
        workspace.runConfiguration = config
        sheet = nil
        guard andRun else { return }
        cancelPendingLaunch()
        let token = UUID()
        launchToken = token
        let task = Task { @MainActor [weak self] in
            guard let self else { return }
            defer { if self.launchToken == token { self.pendingLaunch = nil } }
            guard let target = await self.workspace.resolveRunTarget() else {
                if !Task.isCancelled, self.launchToken == token {
                    self.problem = "Could not resolve a runnable command from that configuration."
                }
                return
            }
            guard !Task.isCancelled, self.launchToken == token else { return }
            await self.launch(target, token: token)
        }
        pendingLaunch = task
        await task.value
    }

    private func launch(_ target: RunTarget, token: UUID, extraDirtyFile: OpenFile? = nil) async {
        func isStillCurrent() -> Bool { !Task.isCancelled && launchToken == token }

        // 1. Pre-run save contract: flush and save dirty files in the target project (and entry file); abort on any failure/discard/conflict.
        guard await editor.flush(), isStillCurrent() else {
            if isStillCurrent() { problem = "The editor didn't answer; run aborted." }
            return
        }
        let configuredEntry = workspace.runConfiguration?.entryFile.map { Paths.canonical($0) ?? $0 }
        let dirty = workspace.tabs.filter { file in
            file.hasUnsavedText
                && (Paths.contains(target.projectRoot, file.path)
                    || file.path == configuredEntry
                    || file === extraDirtyFile)
        }
        for file in dirty {
            guard isStillCurrent() else { return }
            if file.status == .conflict {
                problem = "Resolve the conflict in \(file.name) before running."
                return
            }
            if settings.autoSaves && file.readOnly == nil {
                guard await save(file) else {
                    problem = "Save failed for \(file.name); run aborted."
                    return
                }
            } else {
                switch await ask(file) {
                case .save:
                    guard isStillCurrent(), await save(file) else {
                        if isStillCurrent() { problem = "Save failed for \(file.name); run aborted." }
                        return
                    }
                case .discard, .cancel:
                    // Never execute stale disk contents while unsaved edits remain open.
                    return
                }
            }
        }

        // 2. Start process and reveal Output drawer.
        let folders = await workspace.shellFolders()
        guard isStillCurrent() else { return }
        drawer = .output
        workspace.runner.start(target, folders: folders)
    }

    private func format(_ file: OpenFile) async {
        await editor.flush()
        await attempt { try await workspace.format(file) }
    }

    // MARK: - Problems

    /// Shows the pane, or hides it if the reader is in it.
    private func toggleProblems() {
        if drawer == .problems, pane == .problems { return closeDrawer() }
        drawer = .problems
        pane = .problems
    }

    func closeDrawer() {
        drawer = nil
        if workspace.selected != nil { focusEditor() } else { pane = .files }
    }

    func open(_ problem: FileProblem) async {
        await jump { try await workspace.open(problem.path, at: problem.diagnostic.range.start, from: problem.server) }
    }

    func focusEditor() {
        pane = .editor
        editor.focus()
    }

    /// Only a choice in the tree opens a file, not a tab switch that moves the selection.
    func showPreview(_ path: String) {
        guard settings.openOnTreeSelect, naming == nil, path != workspace.selected?.path,
            workspace.row(path)?.isFolder == false
        else { return }
        Task { await open(path, preview: true) }
    }

    /// Expands ancestor folders and selects the active editor file in the file tree.
    @discardableResult
    func revealActiveFileInTree() -> String? {
        guard let path = workspace.selected?.path, let tree = workspace.tree(of: path) else { return nil }
        tree.reveal(path)
        guard workspace.row(path) != nil else { return nil }
        treeSelection = path
        return path
    }

    func open(_ path: String, preview: Bool) async {
        await attempt { try await workspace.open(path, preview: preview) }
    }

    func close(_ file: OpenFile) async { await workspace.close(file, ask: ask) }

    private func trash(_ path: String) async {
        await attempt { try await workspace.trash(path) }
        if problem == nil { treeSelection = Paths.parent(path) }
    }

    /// Ends the naming at once, because the field loses the focus next and would drop it.
    func finishNaming(_ name: String) {
        guard let naming else { return }
        self.naming = nil
        Task { await finish(naming, name) }
    }

    private func finish(_ naming: Naming, _ name: String) async {
        let name = name.trimmingCharacters(in: .whitespaces)
        guard !name.isEmpty else { return }
        switch naming {
        case .rename(let path):
            attempt { try workspace.rename(path, to: name) }
            if problem == nil { treeSelection = Paths.join(Paths.parent(path), name) }
        case .create(let folder, let isFolder):
            await attempt { try await workspace.create(name, in: folder, isFolder: isFolder) }
            guard problem == nil else { return }
            treeSelection = Paths.join(folder, name)
            if !isFolder { pane = .editor }
        }
    }
}
