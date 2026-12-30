import EditorModels
import Foundation

public enum CloseAnswer: Sendable { case save, discard, cancel }

/// The folders and tabs of one window.
@MainActor @Observable public final class Workspace: Identifiable {
    public private(set) var trees: [FileTree] = []
    public private(set) var tabs: [OpenFile] = []
    public internal(set) var snapshots: [GitSnapshot] = []
    public private(set) var selected: OpenFile?
    public var selectedSnapshot: GitSnapshot?
    /// The tab that the next opened file replaces.
    public private(set) var preview: OpenFile?
    public private(set) var file: String?
    public private(set) var components: [WorkspaceComponent] = []
    public var activeComponent: WorkspaceComponent?
    public var runConfiguration: RunConfiguration? { didSet { app.save() } }
    public let runner = ProgramRunner()
    public var showsIgnored = false { didSet { for tree in trees { tree.showsIgnored = showsIgnored } } }
    /// The editor of the window.
    @ObservationIgnored public var editor: (any TextEditing)? {
        didSet { for tab in tabs { tab.editor = editor } }
    }
    /// The window's frame, as AppKit writes it.
    @ObservationIgnored public var frame: String?
    /// The width of the file panel in points.
    @ObservationIgnored public var sidebarWidth: Double?
    @ObservationIgnored private var layoutSaveTask: Task<Void, Never>?

    @ObservationIgnored private var closed: [WorkspaceState.Tab] = []
    @ObservationIgnored private var watcher: Watcher?
    @ObservationIgnored private var watched: [String] = []
    @ObservationIgnored private var componentGeneration = 0
    @ObservationIgnored private var componentScan: Task<Void, Never>?
    @ObservationIgnored unowned let app: Workspaces
    /// Files that are on screen without a tab. The servers know them as if they had one.
    @ObservationIgnored private var peeked: [OpenFile] = []
    private(set) var history = History()
    @ObservationIgnored public private(set) lazy var languages = LanguageServices(
        support: app.languages,
        entries: { [weak self] in try self?.file.map { try WorkspaceFile(reading: $0).languages() } ?? [:] })
    @ObservationIgnored public private(set) lazy var git = GitService(workspace: self)

    public nonisolated let id = UUID()
    public var roots: [String] { trees.map(\.root) }
    /// The tree that has a path.
    public func tree(of path: String) -> FileTree? { trees.first { Paths.contains($0.root, path) } }
    /// The visible row of a path.
    public func row(_ path: String) -> FileTree.Row? { tree(of: path)?.rows.first { $0.path == path } }
    public var canReopen: Bool { !closed.isEmpty }
    public var title: String { state.title.isEmpty ? "TinCode" : state.title }

    init(app: Workspaces) { self.app = app }

    // MARK: - State

    public var state: WorkspaceState {
        var state = WorkspaceState()
        state.roots = roots
        state.file = file
        state.tabs = tabs.map(Self.tab)
        state.selected = selected?.path
        state.preview = preview?.path
        state.expanded = trees.flatMap(\.expanded).sorted()
        state.frame = frame
        state.sidebarWidth = sidebarWidth
        state.runConfiguration = runConfiguration
        return state
    }

    private static func tab(_ file: OpenFile) -> WorkspaceState.Tab {
        .init(path: file.path, cursor: file.buffer.place.cursor, scroll: file.buffer.place.scroll)
    }

    /// Updates the saved file panel width and schedules a debounced layout save.
    public func setSidebarWidth(_ width: Double) {
        let rounded = width.rounded()
        guard sidebarWidth != rounded else { return }
        sidebarWidth = rounded
        layoutSaveTask?.cancel()
        layoutSaveTask = Task { @MainActor [weak self] in
            try? await Task.sleep(for: .milliseconds(300))
            guard !Task.isCancelled else { return }
            self?.app.save()
        }
    }

    /// Opens what still exists. A folder that is gone stays in the list.
    func restore(_ state: WorkspaceState) {
        frame = state.frame
        sidebarWidth = state.sidebarWidth
        file = state.file
        runConfiguration = state.runConfiguration
        trees = state.roots.map { root in
            FileTree(
                root: root, expanded: Set(state.expanded.filter { Paths.contains(root, $0) }),
                showsIgnored: showsIgnored)
        }
        for tab in state.tabs {
            // Two paths can name the same file by now.
            guard let path = Paths.canonical(tab.path), app.find(path) == nil, !tabs.contains(where: { $0.path == path }),
                let file = try? load(tab, path)
            else { continue }
            tabs.append(file)
        }
        preview = tabs.first { $0.path == state.preview }
        selected = tabs.first { $0.path == state.selected } ?? tabs.last
        watch()
        refreshComponents()
        git.discover()
    }

    private func load(_ tab: WorkspaceState.Tab, _ path: String) throws -> OpenFile {
        let file = try OpenFile(
            path: path, language: languages.language(of: path), place: .init(cursor: tab.cursor, scroll: tab.scroll),
            settings: app.settings)
        file.editor = editor
        return file
    }

    // MARK: - Roots

    /// Refuses a folder that is inside another root, or around one.
    public func addRoot(_ path: String) throws {
        guard let folder = Paths.canonical(path) else { throw Problem("There is no folder \(path).") }
        if roots.contains(folder) { return }
        try Paths.checkOverlap(of: folder, with: roots)
        let tree = FileTree(root: folder, showsIgnored: showsIgnored)
        guard !tree.isMissing else { throw Problem("\(path) isn't a folder.") }
        trees.append(tree)
        try rootsChanged()
    }

    public func removeRoot(_ root: String) throws {
        trees.removeAll { $0.root == root }
        try rootsChanged()
    }

    /// All open tabs (filesystem-backed files followed by read-only Git snapshots).
    public var allTabs: [EditorTab] {
        tabs.map(EditorTab.file) + snapshots.map(EditorTab.snapshot)
    }

    public func openSnapshot(_ snapshot: GitSnapshot) {
        if let idx = snapshots.firstIndex(where: { $0.kind == snapshot.kind }) {
            let existingID = snapshots[idx].id
            snapshots[idx] = GitSnapshot(
                id: existingID, kind: snapshot.kind, title: snapshot.title,
                language: snapshot.language, baseText: snapshot.baseText,
                modifiedText: snapshot.modifiedText, isBinaryOrTooLarge: snapshot.isBinaryOrTooLarge,
                placeholderMessage: snapshot.placeholderMessage)
            selectedSnapshot = snapshots[idx]
        } else {
            snapshots.append(snapshot)
            selectedSnapshot = snapshot
        }
    }

    public func closeSnapshot(_ id: UUID) {
        snapshots.removeAll { $0.id == id }
        if selectedSnapshot?.id == id {
            selectedSnapshot = snapshots.last
        }
    }

    public func selectSnapshot(_ snapshot: GitSnapshot) {
        selectedSnapshot = snapshot
    }

    private func rootsChanged() throws {
        watch()
        refreshComponents()
        git.discover()
        app.save()
        if let file { try saveWorkspace(as: file) }
    }

    /// Discovers workspace components off the main actor with generation guarding.
    public func refreshComponents() {
        componentScan?.cancel()
        componentGeneration += 1
        let generation = componentGeneration
        let roots = self.roots, showsIgnored = self.showsIgnored
        guard !roots.isEmpty else {
            components = []
            activeComponent = nil
            return
        }
        let worker = Task.detached { WorkspaceDetector.discoverComponents(in: roots, showsIgnored: showsIgnored) }
        componentScan = Task { [weak self] in
            let found = await withTaskCancellationHandler {
                await worker.value
            } onCancel: {
                worker.cancel()
            }
            guard let self, !Task.isCancelled, self.componentGeneration == generation else { return }
            self.components = found
            if let active = self.activeComponent, !found.contains(active) {
                self.activeComponent = nil
            }
        }
    }

    /// Selects a component and expands/reveals its folder in the file tree.
    public func selectComponent(_ component: WorkspaceComponent?) {
        activeComponent = component
        if let component, let tree = tree(of: component.path) {
            tree.reveal(component.path)
            tree.setExpanded(component.path, true)
        }
    }

    /// Resolves the target to run from saved config or active component/file; nil means user must configure.
    public func resolveRunTarget() async -> RunTarget? {
        let folders = await app.languages.folders.value
        let fm = FileManager.default
        if let config = runConfiguration {
            let workDir = Paths.canonical(config.workingDirectory) ?? config.workingDirectory
            let projRoot = Paths.canonical(config.projectRoot) ?? config.projectRoot
            var isWorkDir: ObjCBool = false
            guard fm.fileExists(atPath: workDir, isDirectory: &isWorkDir), isWorkDir.boolValue else { return nil }
            if let command = config.command, !command.isEmpty {
                let rawExe = (command[0] as NSString).expandingTildeInPath
                let exe = Paths.canonical(rawExe) ?? rawExe
                var isExeDir: ObjCBool = false
                guard fm.isExecutableFile(atPath: exe), fm.fileExists(atPath: exe, isDirectory: &isExeDir),
                    !isExeDir.boolValue
                else { return nil }
                return RunTarget(
                    program: exe, arguments: Array(command.dropFirst()) + config.arguments,
                    workingDirectory: workDir, projectRoot: projRoot,
                    title: Paths.name(exe))
            }
            if let rawEntry = config.entryFile {
                let entry = Paths.canonical(rawEntry) ?? rawEntry
                var isEntryDir: ObjCBool = false
                guard fm.fileExists(atPath: entry, isDirectory: &isEntryDir), !isEntryDir.boolValue,
                    let wsRoot = roots.first(where: { Paths.contains($0, projRoot) || Paths.contains($0, entry) }),
                    let compiler = WorkspaceDetector.findTinfoldCompiler(
                        from: projRoot, workspaceRoot: wsRoot, folders: folders, fm: fm)
                else { return nil }
                var args = ["run", entry]
                if !config.arguments.isEmpty { args += ["--"] + config.arguments }
                return RunTarget(
                    program: compiler, arguments: args, workingDirectory: workDir,
                    projectRoot: projRoot, ecosystem: .tinfold, title: Paths.name(entry))
            }
            return nil
        }

        // Auto-detect from active component, active file, or unambiguous single root.
        let projectRoot: String?
        let wsRoot: String?
        if let active = activeComponent {
            projectRoot = active.path
            wsRoot = active.workspaceRoot
        } else if let file = selected, let root = roots.first(where: { Paths.contains($0, file.path) }) {
            projectRoot = languages.projectRoot(of: file) ?? root
            wsRoot = root
        } else if roots.count == 1 {
            projectRoot = roots[0]
            wsRoot = roots[0]
        } else {
            return nil
        }
        guard let projectRoot, let wsRoot else { return nil }
        return WorkspaceDetector.resolveRunTarget(
            in: projectRoot, workspaceRoot: wsRoot, activeFile: selected?.path, folders: folders)
    }

    /// Resolves a run target for the currently open file (or sibling `main.tin` if it has no `main`).
    public func resolveRunCurrentTarget(for file: OpenFile) async -> RunTarget? {
        let folders = await app.languages.folders.value
        let wsRoot = roots.first { Paths.contains($0, file.path) } ?? Paths.parent(file.path)
        let projRoot = languages.projectRoot(of: file) ?? wsRoot
        return WorkspaceDetector.resolveRunCurrentTarget(
            filePath: file.path, text: file.buffer.text, projectRoot: projRoot,
            workspaceRoot: wsRoot, folders: folders)
    }

    /// Checks and records independent Run approval in `LanguageSupport`.
    public func isRunAllowed(_ target: RunTarget, in workspaceRoot: String) -> Bool? {
        app.languages.isAllowed(target.launch, in: workspaceRoot, for: .runProgram)
    }

    public func rememberRunDecision(_ allowed: Bool, for target: RunTarget, in workspaceRoot: String) {
        app.languages.remember(allowed, target.launch, in: workspaceRoot, for: .runProgram)
    }

    public func shellFolders() async -> [String] { await app.languages.folders.value }

    public func saveWorkspace(as path: String) throws {
        // A file that has become unreadable must keep its entries. The reader has agreed to replace any other one.
        let isOwn = path == file && FileManager.default.fileExists(atPath: path)
        var saved = isOwn ? try WorkspaceFile(reading: path) : (try? WorkspaceFile(reading: path)) ?? WorkspaceFile(path: path)
        try saved.write(folders: roots)
        file = Paths.canonical(path) ?? path
        app.save()
    }

    /// After a change to the roots or tabs. Watches the roots, and the folders of open files that are elsewhere.
    private func watch() {
        languages.update(tabs + peeked, roots: roots)
        let others = Set(tabs.map { Paths.parent($0.path) }).filter { folder in
            !roots.contains { Paths.contains($0, folder) }
        }
        let folders = roots + others.sorted()
        guard folders != watched else { return }
        watched = folders
        watcher = Watcher(folders) { [weak self] in self?.diskChanged($0) }
    }

    func diskChanged(_ paths: [String]?) {
        git.diskChanged(paths)
        for tree in trees { tree.update(paths) }
        // A dropped FSEvents batch requires a rescan on the next search.
        for tree in trees {
            languages.filesChanged(paths.map { tree.visible($0) } ?? [tree.root], in: tree.root)
        }
        if paths == nil || paths?.contains(where: WorkspaceDetector.isManifest) == true {
            refreshComponents()
        }
        let changed = paths.map(Set.init)
        // A notice can name only the folder that was moved or deleted.
        for tab in tabs where changed.map({ Paths.ancestry(tab.path).contains(where: $0.contains) }) ?? true {
            Task { await tab.checkDisk() }
        }
    }

    /// Looks at every open file, because a notice can get lost.
    public func checkDisk() { for tab in tabs { Task { await tab.checkDisk() } } }

    // MARK: - Tabs

    /// Shows a file, at `position` if there is one. If another window has the file, that window shows it.
    /// `height` is how far below the top of the editor the line should be. `server` is the one that led to the file.
    public func open(
        _ path: String, preview isPreview: Bool = false, at position: EditorPosition? = nil, height: Double? = nil,
        from server: LanguageServer? = nil
    ) async throws {
        guard let path = Paths.canonical(path) else { throw Problem("There is no file \(path).") }
        // The last key press must not get lost with the old preview tab.
        let hasAllEdits = await flush()
        if let (owner, file) = app.find(path) {
            if !isPreview { owner.keep(file) }
            owner.select(file)
            if owner !== self { app.show(owner) }
            if let position { owner.jump(to: position, height, in: file) }
            return
        }
        if let server { languages.connect(path, to: server) }
        let file = try load(.init(path: path), path)
        if isPreview {
            if let preview, hasAllEdits, !preview.hasUnsavedText { remove(preview) }
            preview = file
        }
        peeked.removeAll { $0.path == path }
        tabs.insert(file, at: selected.flatMap(tabs.firstIndex(of:)).map { $0 + 1 } ?? tabs.count)
        select(file)
        if let position { jump(to: position, height, in: file) }
    }

    public func open(_ match: TextSearchMatch) async throws {
        if let (owner, file) = app.find(match.path), file.status == .missing {
            await owner.flush()
            owner.select(file)
            if owner !== self { app.show(owner) }
            owner.jump(to: match.range.start, nil, in: file)
        } else {
            try await open(match.path, preview: true, at: match.range.start)
        }
    }

    private func jump(to position: EditorPosition, _ height: Double?, in file: OpenFile) {
        history.visit(.init(path: file.path, position: position), isJump: true)
        editor?.move(to: position, height: height, in: file.buffer)
    }

    /// After a move of the cursor in the tab on screen.
    public func cursorMoved(in file: OpenFile) {
        let place = file.buffer.place
        history.visit(.init(path: file.path, position: .init(line: place.line - 1, character: place.column - 1)))
    }

    public var canGoBack: Bool { history.canGoBack }
    public var canGoForward: Bool { history.canGoForward }

    /// Goes to the last place with -1, or to the next one with 1. Passes over files that are gone.
    public func go(_ offset: Int) async throws {
        while let place = history.go(offset) {
            let isOpen = app.find(place.path) != nil
            if isOpen || Paths.canonical(place.path) == place.path {
                return try await open(place.path, preview: !isOpen, at: place.position)
            }
            history.drop(after: offset)
        }
    }

    /// A file that is on screen without a tab, until `endPeek`. `server` is the one that led to it.
    public func peek(_ path: String, from server: LanguageServer) throws -> OpenFile {
        guard let path = Paths.canonical(path) else { throw Problem("There is no file \(path).") }
        if let file = (tabs + peeked).first(where: { $0.path == path }) { return file }
        languages.connect(path, to: server)
        let file = try load(.init(path: path), path)
        peeked.append(file)
        watch()
        return file
    }

    public func endPeek() {
        if peeked.isEmpty { return }
        peeked = []
        watch()
    }

    public func select(_ file: OpenFile) {
        let wasSnapshot = selectedSnapshot != nil
        selectedSnapshot = nil
        guard file !== selected || wasSnapshot else { return }
        selected?.saveAutomatically()
        selected = file
        if let repo = git.repo(owning: file.path) { git.activeRepoID = repo.id }
        watch()
        app.save()
    }

    /// Selects the next tab, or the previous one with -1.
    public func step(_ offset: Int) {
        guard let selected, let index = tabs.firstIndex(of: selected) else { return }
        select(tabs[(index + offset + tabs.count) % tabs.count])
    }

    /// Formats a file as one step that can be undone. Without a limit, it waits until the text changes.
    public func format(_ file: OpenFile, limit: Duration? = nil) async throws {
        guard let edits = await languages.server(of: file)?.formatting(of: file, limit: limit),
            await editor?.apply(edits, to: file.buffer) == true
        else { throw Problem("The language server didn't format \(file.name).") }
    }

    /// Makes the preview tab permanent.
    public func keep(_ file: OpenFile) { if preview === file { preview = nil } }

    /// After an edit in the page.
    public func edited(_ buffer: TextBuffer, reloaded: Bool) {
        guard !reloaded, let file = tabs.first(where: { $0.buffer === buffer }) else { return }
        keep(file)
        file.textChanged()
        // The reader left the tab while this edit was on its way.
        if file !== selected { file.saveAutomatically() }
    }

    public func close(_ file: OpenFile, ask: (OpenFile) async -> CloseAnswer) async {
        if await app.canClose([self], only: file, ask: ask) { remove(file) }
    }

    /// Before the window closes.
    public func canClose(ask: (OpenFile) async -> CloseAnswer) async -> Bool {
        await app.canClose([self], ask: ask)
    }

    /// Gets the last edits, and marks the files that can still have others in the page.
    func findMissingEdits(of file: OpenFile?) async {
        let answers = await flush()
        // Only the tab on screen gets edits, but the reader can have left this one a moment ago.
        for tab in tabs { tab.mayMissEdits = !answers && tab === file ?? selected }
    }

    /// Returns false if the page doesn't answer.
    @discardableResult func flush() async -> Bool { await editor?.flush() ?? true }

    private func remove(_ file: OpenFile) {
        guard let index = tabs.firstIndex(of: file) else { return }
        file.close()
        closed.append(Self.tab(file))
        keep(file)
        tabs.remove(at: index)
        if selected === file { selected = tabs.isEmpty ? nil : tabs[min(index, tabs.count - 1)] }
        watch()
        app.save()
    }

    /// Opens the last closed tab where the reader left it.
    public func reopen() async throws {
        while let tab = closed.popLast() {
            guard let path = Paths.canonical(tab.path) else { continue }
            if app.find(path) != nil { return try await open(path) }
            let file = try load(tab, path)
            tabs.append(file)
            return select(file)
        }
    }

    /// The window is gone.
    func end() {
        layoutSaveTask?.cancel()
        componentScan?.cancel()
        git.stop()
        runner.stop()
        watcher = nil
        languages.stop()
        for tab in tabs { tab.close() }
    }

    // MARK: - Changes to files

    public func create(_ name: String, in folder: String, isFolder: Bool) async throws {
        let path = try newPath(name, in: folder)
        if isFolder {
            guard mkdir(path, 0o777) == 0 else { throw Self.creationProblem(name) }
        } else {
            let file = Darwin.open(path, O_WRONLY | O_CREAT | O_EXCL, 0o666)
            guard file >= 0 else { throw Self.creationProblem(name) }
            Darwin.close(file)
        }
        for tree in trees where Paths.contains(tree.root, path) {
            tree.update([path])
            tree.reveal(path)
        }
        if !isFolder { try await open(path) }
    }

    private static func creationProblem(_ name: String) -> Problem {
        errno == EEXIST ? .taken(name) : .system("Can't create \(name)")
    }

    /// Open files keep their tabs, edits and undo history.
    public func rename(_ path: String, to name: String) throws {
        if name == Paths.name(path) { return }
        let new = try newPath(name, in: Paths.parent(path), for: path)
        guard Self.move(path, to: new) else {
            throw errno == EEXIST ? Problem.taken(name) : .system("Can't rename \(Paths.name(path))")
        }
        app.moved(path, to: new)
    }

    /// Never replaces a file. On most disks, a name that differs only in its case is the same file.
    private static func move(_ old: String, to new: String) -> Bool {
        if renamex_np(old, new, UInt32(RENAME_EXCL)) == 0 { return true }
        // Some network disks can't do both in one step.
        guard errno == ENOTSUP else { return false }
        var from = stat(), to = stat()
        if lstat(old, &from) == 0, lstat(new, &to) == 0, from.st_dev != to.st_dev || from.st_ino != to.st_ino {
            errno = EEXIST
            return false
        }
        return Darwin.rename(old, new) == 0
    }

    /// `old` is the path before a new name.
    private func newPath(_ name: String, in folder: String, for old: String? = nil) throws -> String {
        guard !name.isEmpty, name != ".", name != "..", !name.contains("/") else {
            throw Problem("\"\(name)\" can't be a name.")
        }
        let path = Paths.join(folder, name)
        // A deleted file can still have a tab, and two tabs must not have the same path.
        if app.hasTab(in: path, exceptIn: old) { throw Problem("A deleted file named \(name) is still open.") }
        return path
    }

    /// Files with unsaved edits stay open.
    public func trash(_ path: String) async throws {
        guard await app.flush() else { throw Problem("The editor doesn't answer, so the last edits may be missing.") }
        try FileManager.default.trashItem(at: URL(fileURLWithPath: path), resultingItemURL: nil)
        app.trashed(path)
    }

    func moved(_ old: String, to new: String) {
        for tab in tabs {
            guard let path = Paths.moved(tab.path, from: old, to: new) else { continue }
            tab.moved(to: path, language: languages.language(of: path))
        }
        for tree in trees { tree.move(old, to: new) }
        history.moved(old, to: new)
        if let file { self.file = Paths.moved(file, from: old, to: new) ?? file }
        // Another window can have renamed the root of this one.
        let renamed = trees.map { tree in
            Paths.moved(tree.root, from: old, to: new).map {
                FileTree(root: $0, expanded: tree.expanded, showsIgnored: showsIgnored)
            } ?? tree
        }
        if renamed.map(\.root) != roots {
            trees = renamed
            if let file { try? saveWorkspace(as: file) }
        }
        watch()
        app.save()
    }

    func trashed(_ path: String) {
        for tab in tabs where Paths.contains(path, tab.path) && !tab.hasUnsavedText { remove(tab) }
        diskChanged([path] + tabs.map(\.path).filter { Paths.contains(path, $0) })
    }
}

extension OpenFile: Equatable {
    public nonisolated static func == (a: OpenFile, b: OpenFile) -> Bool { a === b }
}
