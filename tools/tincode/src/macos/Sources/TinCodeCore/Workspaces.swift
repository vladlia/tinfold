import EditorModels
import Foundation

/// The workspaces of all windows. A file is open in at most one of them.
@MainActor @Observable public final class Workspaces {
    public private(set) var open: [Workspace] = []
    public private(set) var recent: [WorkspaceState] = []
    public let settings: Settings
    let languages: LanguageSupport
    public let git = GitCoordinator()
    /// The servers of closed windows, until they have ended.
    @ObservationIgnored private var endings: [Task<Void, Never>] = []
    /// Brings the window of a workspace forward, and makes it if there is none yet.
    @ObservationIgnored public var show: (Workspace) -> Void = { _ in }

    /// Closes the window of a workspace.
    @ObservationIgnored public var hide: (Workspace) -> Void = { _ in }
    /// The workspace of the window in front.
    @ObservationIgnored public weak var front: Workspace?

    @ObservationIgnored private let stateFile: URL
    private static let recentCount = 20

    /// `folder` keeps the state. It is created when it is first needed.
    public convenience init(folder: URL, settings: Settings) {
        self.init(folder: folder, settings: settings, languages: LanguageSupport(folder: folder))
    }

    /// `languages` replaces the reader's language settings.
    init(folder: URL, settings: Settings, languages: LanguageSupport) {
        self.settings = settings
        self.languages = languages
        stateFile = folder.appendingPathComponent("state.json")
    }

    // MARK: - Opening

    /// An empty window.
    @discardableResult public func add() -> Workspace {
        let workspace = Workspace(app: self)
        open.append(workspace)
        show(workspace)
        return workspace
    }

    /// Opens folders, workspace files and files. All folders share one window, and files open in it if it has them.
    public func open(_ paths: [String]) async throws {
        var folders: [String] = [], files: [String] = []
        for path in paths {
            guard let path = Paths.canonical(path) else { throw Problem("There is no file or folder \(path).") }
            var isFolder: ObjCBool = false
            FileManager.default.fileExists(atPath: path, isDirectory: &isFolder)
            if isFolder.boolValue {
                folders.append(path)
            } else if path.hasSuffix("." + WorkspaceFile.ending) {
                try openWorkspace(path)
            } else {
                files.append(path)
            }
        }
        if !folders.isEmpty { try openFolders(folders) }
        for file in files {
            let owner = find(file)?.0 ?? open.first { $0.tree(of: file) != nil }
            let workspace = owner ?? front ?? open.last ?? add()
            try await workspace.open(file)
            show(workspace)
        }
    }

    private func openFolders(_ folders: [String]) throws {
        if let workspace = open.first(where: { Set(folders).isSubset(of: $0.roots) }) { return show(workspace) }
        if let known = recent.first(where: { $0.file == nil && Set($0.roots) == Set(folders) }) {
            return restore(known)
        }
        // Check the folders before a window opens.
        let workspace = Workspace(app: self)
        for folder in folders { try workspace.addRoot(folder) }
        start(workspace)
    }

    private func openWorkspace(_ path: String) throws {
        if let workspace = open.first(where: { $0.file == path }) { return show(workspace) }
        var state = recent.first { $0.file == path } ?? WorkspaceState()
        state.file = path
        state.roots = try WorkspaceFile(reading: path).roots()
        start(state)
    }

    /// Opens a recent workspace with its tabs.
    public func restore(_ state: WorkspaceState) {
        if let workspace = open.first(where: { $0.state.isSame(as: state) }) { return show(workspace) }
        openAgain(state)
    }

    private func openAgain(_ state: WorkspaceState) {
        var state = state
        // The file can have other folders by now.
        if let file = state.file, let roots = try? WorkspaceFile(reading: file).roots() { state.roots = roots }
        start(state)
    }

    private func start(_ state: WorkspaceState) {
        let workspace = Workspace(app: self)
        // Files that are open in another window stay there.
        workspace.restore(state)
        start(workspace)
    }

    /// A window without folders or files has nothing to keep.
    private func start(_ workspace: Workspace) {
        let empty = open.first { $0.roots.isEmpty && $0.tabs.isEmpty }
        open.append(workspace)
        show(workspace)
        if let empty { close(empty) }
        save()
    }

    // MARK: - Closing

    /// Before the app quits.
    public func canQuit(ask: (OpenFile) async -> CloseAnswer) async -> Bool { await canClose(open, ask: ask) }

    /// Saves what it can and asks about the rest. Nothing is discarded before the reader has answered for all files.
    func canClose(
        _ workspaces: [Workspace], only file: OpenFile? = nil, ask: (OpenFile) async -> CloseAnswer
    ) async -> Bool {
        var discarded: [UUID: Int] = [:]
        // The reader can edit again while a question is open, so look at all files after each one.
        while true {
            for workspace in workspaces { await workspace.findMissingEdits(of: file) }
            let files = file.map { [$0] } ?? workspaces.flatMap(\.tabs)
            guard let next = files.first(where: { $0.losesText && discarded[$0.id] != $0.buffer.version }) else {
                return true
            }
            next.saveAutomatically()
            guard next.losesText else { continue }
            let status = next.status
            switch await ask(next) {
            case .cancel: return false
            case .discard: discarded[next.id] = next.buffer.version
            case .save:
                await flush()
                // The answer was about another question.
                if next.status != status { continue }
                do { try next.status == .conflict ? next.keepMine() : next.save() } catch { return false }
            }
        }
    }

    /// Closes after `canClose`.
    public func close(_ workspace: Workspace) {
        remember(workspace.state)
        workspace.end()
        endings += workspace.languages.endings
        open.removeAll { $0 === workspace }
        hide(workspace)
        save()
    }

    /// Before the app ends. Takes no longer than a server gets.
    public func stopServers() async {
        for workspace in open {
            workspace.languages.stop()
            endings += workspace.languages.endings
        }
        for ending in endings { await ending.value }
    }

    private func remember(_ state: WorkspaceState) {
        recent.removeAll { $0.isSame(as: state) }
        if !state.roots.isEmpty { recent.insert(state, at: 0) }
        recent = Array(recent.prefix(Self.recentCount))
    }

    public func forgetRecent() {
        recent = []
        save()
    }

    // MARK: - State

    /// Opens the windows of the last run.
    public func restoreAll() {
        guard let data = try? Data(contentsOf: stateFile),
            let saved = try? JSONDecoder().decode(SavedState.self, from: data)
        else { return }
        recent = saved.recent
        // Two windows can have the same folders, or none.
        for state in saved.open { openAgain(state) }
    }

    public func save() {
        let state = SavedState(open: open.map(\.state), recent: recent)
        guard let data = try? JSONEncoder().encode(state) else { return }
        try? FileManager.default.createDirectory(
            at: stateFile.deletingLastPathComponent(), withIntermediateDirectories: true)
        // Losing it costs only the window layout, so a failure isn't worth a message.
        try? data.write(to: stateFile, options: .atomic)
    }

    // MARK: - Files of all windows

    func find(_ path: String) -> (Workspace, OpenFile)? {
        for workspace in open {
            if let file = workspace.tabs.first(where: { $0.path == path }) { return (workspace, file) }
        }
        return nil
    }

    /// Whether a tab has this path or one inside it, on a disk that may ignore the case of letters.
    func hasTab(in path: String, exceptIn old: String?) -> Bool {
        open.contains { workspace in
            workspace.tabs.contains { tab in
                Paths.contains(path.lowercased(), tab.path.lowercased())
                    && !(old.map { Paths.contains($0, tab.path) } ?? false)
            }
        }
    }

    /// Returns false if a page doesn't answer.
    @discardableResult func flush() async -> Bool {
        var answers = true
        for workspace in open where await !workspace.flush() { answers = false }
        return answers
    }
    func moved(_ old: String, to new: String) { for workspace in open { workspace.moved(old, to: new) } }
    func trashed(_ path: String) { for workspace in open { workspace.trashed(path) } }

    /// When the app loses the focus.
    public func saveFiles() async {
        await flush()
        for workspace in open { for file in workspace.tabs { file.saveAutomatically() } }
        save()
    }
}
