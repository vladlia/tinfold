import EditorModels
import Foundation

/// The language servers of one window: one for each root and language. Languages with the same server share it.
@MainActor @Observable public final class LanguageServices {
    public enum Status {
        /// There is no server, for this reason.
        case unavailable(String)
        /// The app looks for a server, or waits for an answer about trust.
        case choosing
        case server(LanguageServer)
    }

    private struct Key: Hashable {
        let workspaceRoot: String
        let projectRoot: String
        let language: String
    }

    private struct ProjectCacheKey: Hashable {
        let workspaceRoot: String
        let folder: String
        let language: String
    }

    public private(set) var servers: [LanguageServer] = []
    private var statuses: [Key: Status] = [:]
    @ObservationIgnored private var projectCache: [ProjectCacheKey: ResolvedProject?] = [:]
    @ObservationIgnored private var files: [OpenFile] = []
    @ObservationIgnored private var roots: [String] = []
    /// Files outside the roots, such as those of a library, with the server that led to them.
    @ObservationIgnored private var guests: [String: Key] = [:]
    /// One choice at a time, so that two languages don't ask about the same server.
    @ObservationIgnored private var choosing: Task<Void, Never>?
    @ObservationIgnored private var ask: ((Launch, String) async -> Bool?)?
    /// Servers that are on their way out.
    @ObservationIgnored private(set) var endings: [Task<Void, Never>] = []
    @ObservationIgnored private let support: LanguageSupport
    /// The entries of the workspace file.
    @ObservationIgnored private let entries: () throws -> [String: LanguageTable.Entry]
    @ObservationIgnored var timing = LanguageServer.Timing()

    init(support: LanguageSupport, entries: @escaping () throws -> [String: LanguageTable.Entry]) {
        self.support = support
        self.entries = entries
    }

    private func table() throws -> LanguageTable { try support.table(workspace: entries()) }

    /// A broken file must not keep the text from opening. The status of the server says what is wrong.
    func language(of path: String) -> String { ((try? table()) ?? LanguageTable()).language(of: path) }

    // MARK: - Servers

    /// Starts servers from now on. `ask` gets a program and the root that names it. Nil means no answer.
    public func start(ask: @escaping (Launch, String) async -> Bool?) {
        self.ask = ask
        update(files, roots: roots)
    }

    /// After any change to the open files or the roots.
    func update(_ files: [OpenFile], roots: [String]) {
        self.files = files
        self.roots = roots
        guard ask != nil else { return }
        let activeKeys = Set(files.compactMap(key))
        for key in statuses.keys where !roots.contains(key.workspaceRoot) { statuses[key] = nil }
        for key in activeKeys where statuses[key] == nil {
            statuses[key] = .choosing
            let last = choosing
            choosing = Task { [weak self] in
                await last?.value
                await self?.choose(key)
            }
        }
        connect()
    }

    /// Invalidates cached project resolutions when manifests change and reconciles obsolete project sessions.
    func invalidateProjects(in workspaceRoot: String) {
        projectCache = projectCache.filter { $0.key.workspaceRoot != workspaceRoot }
        let activeKeys = Set(files.compactMap(key))
        for existing in statuses.keys where existing.workspaceRoot == workspaceRoot && !activeKeys.contains(existing) {
            statuses[existing] = nil
        }
        update(files, roots: roots)
    }

    /// A file outside the roots gets this server, whatever its language. Call this before the file opens.
    func connect(_ path: String, to server: LanguageServer) {
        guests[path] = statuses.first { if case .server(let other) = $0.value { other === server } else { false } }?.key
    }

    private func resolvedProject(for file: OpenFile, in workspaceRoot: String) -> ResolvedProject? {
        let cacheKey = ProjectCacheKey(
            workspaceRoot: workspaceRoot, folder: Paths.parent(file.path), language: file.buffer.language)
        if let cached = projectCache[cacheKey] { return cached }
        let resolved = WorkspaceDetector.resolveProject(
            for: file.path, in: workspaceRoot, language: file.buffer.language)
        projectCache[cacheKey] = resolved
        return resolved
    }

    private func key(of file: OpenFile) -> Key? {
        if let workspaceRoot = roots.first(where: { Paths.contains($0, file.path) }) {
            let projectRoot = resolvedProject(for: file, in: workspaceRoot)?.projectRoot ?? workspaceRoot
            return Key(workspaceRoot: workspaceRoot, projectRoot: projectRoot, language: file.buffer.language)
        }
        return guests[file.path].flatMap { roots.contains($0.workspaceRoot) ? $0 : nil }
    }

    private func connect() {
        let used = statuses.values.compactMap { if case .server(let server) = $0 { server } else { nil } }
        for server in servers where !used.contains(where: { $0 === server }) { end(server) }
        // A file leaves its old server before another one gets it.
        for server in servers { server.close(except: files.filter { self.server(of: $0) === server }) }
        for server in servers { server.open(files.filter { self.server(of: $0) === server }) }
    }

    private func end(_ server: LanguageServer) {
        servers.removeAll { $0 === server }
        endings.append(Task { await server.stop() })
    }

    /// Takes the first server that is there and that the reader allows.
    private func choose(_ key: Key) async {
        let status = await find(key)
        // The root can be gone by now.
        guard case .choosing? = statuses[key] else { return }
        statuses[key] = status
        connect()
    }

    private func find(_ key: Key) async -> Status {
        let folders = await support.folders.value
        let detected = WorkspaceDetector.resolveProject(
            for: key.projectRoot, in: key.workspaceRoot, language: key.language)
        let candidates: [LanguageTable.Candidate]
        do { candidates = try table().servers(for: key.language, detected: detected) } catch {
            return .unavailable(error.localizedDescription)
        }
        if candidates.isEmpty { return .unavailable("There is no server for \(key.language).") }
        var refused: LanguageTable.Candidate?, reason = ""
        var tried: Set<Launch> = []
        for candidate in candidates {
            // After a no, no entry of the workspace file counts.
            if refused?.isFromWorkspace == true, candidate.isFromWorkspace { continue }
            let resolveBase = candidate.provenance == .detectedExecutable ? key.projectRoot : key.workspaceRoot
            guard let launch = candidate.launch(in: resolveBase, folders), tried.insert(launch).inserted else {
                continue
            }
            if candidate.needsTrust, await !isAllowed(launch, key.workspaceRoot) {
                refused = candidate
                reason = "\(launch.command) wasn't allowed. "
                continue
            }
            if let server = servers.first(where: { $0.root == key.projectRoot && $0.launch == launch }) {
                return .server(server)
            }
            // The root or project assignment can be gone after a question.
            guard case .choosing? = statuses[key] else { return .choosing }
            let server = LanguageServer(launch, root: key.projectRoot, folders: folders, timing: timing)
            servers.append(server)
            return .server(server)
        }
        let names = Set(candidates.map { $0.command[0] }).sorted().joined(separator: " or ")
        return .unavailable("\(reason)TinCode didn't find \(names).")
    }

    private func isAllowed(_ launch: Launch, _ root: String) async -> Bool {
        if let known = support.isAllowed(launch, in: root) { return known }
        guard let answer = await ask?(launch, root) else { return false }
        support.remember(answer, launch, in: root)
        return answer
    }

    /// Starts the server of a file again, with the present settings, and asks again about refused ones.
    public func restart(for file: OpenFile) {
        guard let key = key(of: file) else { return }
        support.forgetRefusals(in: key.workspaceRoot)
        projectCache = projectCache.filter { $0.key.workspaceRoot != key.workspaceRoot }
        let old = server(of: file)
        // The settings can name other endings now.
        if let table = try? table() { for file in files { file.setLanguage(table.language(of: file.path)) } }
        for (other, status) in statuses where other.projectRoot == key.projectRoot {
            switch status {
            case .server(let server) where server === old: statuses[other] = nil
            case .unavailable: statuses[other] = nil
            default: break
            }
        }
        update(files, roots: roots)
    }

    /// The window is gone.
    func stop() {
        ask = nil
        statuses = [:]
        projectCache = [:]
        choosing?.cancel()
        for server in servers { end(server) }
    }

    func filesChanged(_ paths: [String], in workspaceRoot: String) {
        let isDroppedBatch = paths == [workspaceRoot]
        let affectsManifest = isDroppedBatch || paths.contains { path in
            WorkspaceDetector.isManifest(path)
                || projectCache.keys.contains { $0.workspaceRoot == workspaceRoot && Paths.contains(path, $0.folder) }
                || statuses.keys.contains { $0.workspaceRoot == workspaceRoot && Paths.contains(path, $0.projectRoot) }
        }
        if affectsManifest {
            invalidateProjects(in: workspaceRoot)
        }
        for server in servers where Paths.contains(workspaceRoot, server.root) {
            if isDroppedBatch {
                server.filesChanged([server.root])
            } else {
                let relevant = paths.filter { Paths.contains(server.root, $0) || Paths.contains($0, server.root) }
                if !relevant.isEmpty { server.filesChanged(relevant) }
            }
        }
    }

    // MARK: - For the window

    public func projectRoot(of file: OpenFile) -> String? { key(of: file)?.projectRoot }

    public func ecosystem(of file: OpenFile) -> Ecosystem? {
        guard let wsRoot = roots.first(where: { Paths.contains($0, file.path) }) else { return nil }
        return resolvedProject(for: file, in: wsRoot)?.ecosystem
    }

    public func status(of file: OpenFile) -> Status {
        guard let key = key(of: file) else {
            return .unavailable("Open the folder of this file to use a language server.")
        }
        return statuses[key] ?? .choosing
    }

    public func server(of file: OpenFile) -> LanguageServer? {
        if let key = key(of: file), case .server(let server)? = statuses[key] { server } else { nil }
    }

    public func report(on file: OpenFile) -> LanguageServer.Report? { server(of: file)?.reports[file.path] }
}
