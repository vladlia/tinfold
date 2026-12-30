import EditorModels
import Foundation

/// One running language server for one root, with the files that it knows.
@MainActor @Observable public final class LanguageServer {
    public enum State: Equatable { case starting, ready, failed(String) }

    /// What the server says about a file.
    public struct Report {
        public let diagnostics: [EditorDiagnostic]
        /// Counts the reports of all files.
        public let revision: Int
        /// The server's own form, which it wants back in a question about code actions.
        let items: [[String: Any]]
    }

    private struct Progress {
        var title = ""
        var details = ""
    }

    private struct Question {
        /// An edit makes the answer useless.
        let file: UUID?
        let continuation: CheckedContinuation<Message?, Never>
    }

    private struct Document {
        let file: OpenFile
        let uri: String
        let language: String
    }

    public private(set) var state = State.starting
    /// The end of what the server wrote for people.
    public private(set) var log = ""
    /// By path, also for files that aren't open.
    public private(set) var reports: [String: Report] = [:]
    private(set) var capabilities = Capabilities(nil)
    /// How far the server is, by question.
    private var works: [Int: Progress] = [:]
    /// Counts the times that the server had new semantic tokens for the same text.
    public private(set) var tokensRevision = 0

    public nonisolated let root: String
    public nonisolated let launch: Launch
    @ObservationIgnored private let folders: [String]
    @ObservationIgnored private var process: ServerProcess?
    /// Counts the processes.
    @ObservationIgnored private var starts = 0
    @ObservationIgnored private var documents: [UUID: Document] = [:]
    /// Files with changes for a server that wants the whole text.
    @ObservationIgnored private var unsent: Set<UUID> = []
    @ObservationIgnored private var sending: Task<Void, Never>?
    @ObservationIgnored private var waiting: [Int: Question] = [:]
    @ObservationIgnored private var lastID = 0
    @ObservationIgnored private var lastRevision = 0
    /// The IDs of the server's requests to hear about changes on disk.
    @ObservationIgnored private var fileWatches: Set<String> = []
    @ObservationIgnored private var crashes: [ContinuousClock.Instant] = []
    @ObservationIgnored private var restart: Task<Void, Never>?
    @ObservationIgnored private var isStopped = false
    @ObservationIgnored private let timing: Timing
    private static let logLimit = 1 << 16

    /// How long to wait for a server.
    struct Timing {
        var restart = Duration.seconds(1)
        /// For the answer to `initialize`.
        var start = Duration.seconds(30)
        /// How long a server can go without reading.
        var write: TimeInterval = 10
    }

    init(_ launch: Launch, root: String, folders: [String], timing: Timing) {
        self.launch = launch
        self.root = root
        self.folders = folders
        self.timing = timing
        start()
    }

    // MARK: - Life

    private func start() {
        state = .starting
        capabilities = Capabilities(nil)
        fileWatches = []
        starts += 1
        let number = starts
        do {
            process = try ServerProcess(launch, in: root, folders, writeLimit: timing.write) { [weak self] event in
                // A process that was replaced has nothing to say.
                if let self, number == starts { handle(event) }
            }
        } catch { return state = .failed("Can't start \(launch.program): \(error.localizedDescription)") }
        Task {
            guard let answer = await ask("initialize", Capabilities.handshake(launch, root), limit: timing.start) else {
                // It can't work without this, so it counts as a crash.
                if number == starts, !isStopped { process?.end() }
                return
            }
            capabilities = Capabilities(answer)
            state = .ready
            tell("initialized", [:])
            for document in documents.values { open(document) }
        }
    }

    private func handle(_ event: ServerProcess.Event) {
        switch event {
        case .message(let body): receive(body)
        case .log(let text): write(text)
        case .ended(let reason): crashed(reason)
        }
    }

    private func write(_ text: String) {
        log += text
        if log.utf8.count > Self.logLimit { log = String(log.suffix(Self.logLimit / 2)) }
    }

    /// Starts again after a moment, but not for ever.
    private func crashed(_ reason: String) {
        write(reason + "\n")
        forget()
        guard !isStopped else { return }
        let now = ContinuousClock.now
        crashes = crashes.filter { now - $0 < .seconds(60) } + [now]
        guard crashes.count < 3 else { return state = .failed("The server ended three times in a minute.") }
        state = .starting
        restart = Task { [weak self, timing] in
            try? await Task.sleep(for: timing.restart)
            if !Task.isCancelled { self?.start() }
        }
    }

    private func forget() {
        process = nil
        reports = [:]
        unsent = []
        for id in Array(waiting.keys) { finish(id, nil) }
    }

    /// Asks the server to end, and stops it if it doesn't in time.
    func stop(within limit: Duration = .seconds(2)) async {
        isStopped = true
        restart?.cancel()
        close(except: [])
        guard let process else { return }
        let deadline = ContinuousClock.now + limit
        let wasReady = state == .ready
        if wasReady { _ = await ask("shutdown", nil, limit: limit) }
        process.send(["jsonrpc": "2.0", "method": "exit"])
        while process.isRunning, ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(10)) }
        process.end()
        self.process = nil
        forget()
    }

    // MARK: - Messages

    private func tell(_ method: String, _ parameters: [String: Any]) {
        process?.send(["jsonrpc": "2.0", "method": method, "params": parameters])
    }

    private func ask(_ method: String, _ parameters: [String: Any]?, limit: Duration? = nil) async -> Any? {
        await exchange(method, parameters, limit: limit)?.body["result"]
    }

    /// The answer or error of the server. Nil if it ends, or if the caller no longer waits.
    private func exchange(
        _ method: String, _ parameters: [String: Any]?, about file: UUID? = nil, limit: Duration? = nil,
        isLong: Bool = false
    ) async -> Message? {
        guard let process else { return nil }
        lastID += 1
        let id = lastID
        let timer = limit.map { limit in
            Task { [weak self] in
                try? await Task.sleep(for: limit)
                if !Task.isCancelled { self?.cancel(id) }
            }
        }
        defer { timer?.cancel() }
        return await withTaskCancellationHandler {
            await withCheckedContinuation { (continuation: CheckedContinuation<Message?, Never>) in
                waiting[id] = Question(file: file, continuation: continuation)
                var body: [String: Any] = ["jsonrpc": "2.0", "id": id, "method": method]
                if var parameters {
                    if isLong { parameters["workDoneToken"] = id }
                    body["params"] = parameters
                }
                process.send(body)
            }
        } onCancel: {
            Task { @MainActor [weak self] in self?.cancel(id) }
        }
    }

    private func cancel(_ id: Int) {
        guard waiting[id] != nil else { return }
        tell("$/cancelRequest", ["id": id])
        finish(id, nil)
    }

    private func finish(_ id: Int, _ answer: Message?) {
        if works[id] != nil { works[id] = nil }
        waiting.removeValue(forKey: id)?.continuation.resume(returning: answer)
    }

    private func cancelQuestions(about document: Document) {
        for (id, question) in waiting where question.file == document.file.id { cancel(id) }
    }

    private func receive(_ body: [String: Any]) {
        guard let method = body["method"] as? String else {
            if let id = body["id"] as? Int { finish(id, Message(body: body)) }
            if let error = body["error"] as? [String: Any] { write("\(error["message"] ?? error)\n") }
            return
        }
        let parameters = body["params"] as? [String: Any] ?? [:]
        if let id = body["id"] {
            process?.send(["jsonrpc": "2.0", "id": id].merging(answer(method, parameters)) { $1 })
        } else if method == "textDocument/publishDiagnostics" {
            publish(parameters)
        } else if method == "$/progress" {
            showProgress(parameters)
        } else if method == "window/logMessage" || method == "window/showMessage" {
            write("\(parameters["message"] ?? "")\n")
        }
    }

    private func showProgress(_ parameters: [String: Any]) {
        guard let id = parameters["token"] as? Int, waiting[id] != nil,
            let value = parameters["value"] as? [String: Any]
        else { return }
        var progress = works[id] ?? Progress()
        progress.title = value["title"] as? String ?? progress.title
        progress.details = [value["message"] as? String, (value["percentage"] as? Int).map { "\($0)%" }]
            .compactMap { $0 }.joined(separator: " ")
        works[id] = value["kind"] as? String == "end" ? nil : progress
    }

    /// What the server says about a question that takes long.
    public var progress: String? { works.values.first.map { $0.details.isEmpty ? $0.title : "\($0.title) \($0.details)" } }

    /// Some servers wait for an answer to each question.
    private func answer(_ method: String, _ parameters: [String: Any]) -> [String: Any] {
        switch method {
        case "workspace/configuration":
            return ["result": (parameters["items"] as? [Any] ?? []).map { _ in NSNull() }]
        case "workspace/workspaceFolders":
            return ["result": [["uri": Paths.uri(root, isFolder: true), "name": Paths.name(root)]]]
        case "workspace/applyEdit": return ["result": ["applied": false]]
        case "client/registerCapability":
            for item in parameters["registrations"] as? [[String: Any]] ?? []
            where item["method"] as? String == "workspace/didChangeWatchedFiles" {
                if let id = item["id"] as? String { fileWatches.insert(id) }
            }
            return ["result": NSNull()]
        case "client/unregisterCapability":
            // The protocol spells it this way.
            for item in parameters["unregisterations"] as? [[String: Any]] ?? [] {
                if let id = item["id"] as? String { fileWatches.remove(id) }
            }
            return ["result": NSNull()]
        case "workspace/semanticTokens/refresh":
            tokensRevision += 1
            return ["result": NSNull()]
        case "window/workDoneProgress/create", "window/showMessageRequest",
            "workspace/diagnostic/refresh":
            return ["result": NSNull()]
        default: return ["error": ["code": -32601, "message": "TinCode doesn't know \(method)."]]
        }
    }

    private func publish(_ parameters: [String: Any]) {
        guard let uri = (parameters["uri"] as? String).flatMap(URL.init(string:)), uri.isFileURL,
            let items = parameters["diagnostics"] as? [[String: Any]]
        else { return }
        let path = uri.path
        // A report about an older version of the text is wrong by now, and another one follows.
        if let version = parameters["version"] as? Int,
            let document = documents.values.first(where: { $0.file.path == path }),
            document.file.buffer.version != version
        {
            return
        }
        lastRevision += 1
        let known = items.compactMap { item in EditorDiagnostic(item, in: uri).map { (item: item, diagnostic: $0) } }
        // Many servers report on each file that they read, mostly without a problem.
        reports[path] =
            known.isEmpty
            ? nil : Report(diagnostics: known.map(\.diagnostic), revision: lastRevision, items: known.map(\.item))
    }

    // MARK: - Files

    /// The server knows a file by its path, so a new name is another file.
    private func isSame(_ document: Document, _ file: OpenFile) -> Bool {
        document.uri == Paths.uri(file.path) && document.language == file.buffer.language
    }

    func close(except files: [OpenFile]) {
        let files = Dictionary(uniqueKeysWithValues: files.map { ($0.id, $0) })
        for (id, document) in documents where files[id].map({ isSame(document, $0) }) != true {
            documents[id] = nil
            close(document)
        }
    }

    func open(_ files: [OpenFile]) {
        for file in files where documents[file.id] == nil {
            let document = Document(file: file, uri: Paths.uri(file.path), language: file.buffer.language)
            documents[file.id] = document
            file.buffer.onChange = { [weak self] in self?.changed(document, $0) }
            file.onSave = { [weak self] in self?.saved(document) }
            if state == .ready { open(document) }
        }
    }

    private func open(_ document: Document) {
        guard capabilities.followsTabs else { return }
        let buffer = document.file.buffer
        let item: [String: Any] = [
            "uri": document.uri, "languageId": document.language, "version": buffer.version, "text": buffer.text,
        ]
        tell("textDocument/didOpen", ["textDocument": item])
    }

    private func close(_ document: Document) {
        document.file.buffer.onChange = nil
        document.file.onSave = nil
        unsent.remove(document.file.id)
        cancelQuestions(about: document)
        guard state == .ready, capabilities.followsTabs else { return }
        tell("textDocument/didClose", ["textDocument": ["uri": document.uri]])
    }

    private func changed(_ document: Document, _ edit: TextBuffer.Edit?) {
        guard state == .ready else { return }
        cancelQuestions(about: document)
        switch capabilities.sync {
        case .none: break
        case .incremental:
            guard let edit else { return sendText(of: document) }
            // From the end to the start, so that a change doesn't move the place of the next one.
            send(edit.changes.reversed().map { ["range": $0.range.message, "text": $0.text] }, of: document)
        case .full:
            // One copy of the text for many letters.
            unsent.insert(document.file.id)
            guard sending == nil else { return }
            sending = Task { [weak self] in
                try? await Task.sleep(for: .milliseconds(200))
                self?.sendChanges()
            }
        }
    }

    private func send(_ changes: [[String: Any]], of document: Document) {
        let item: [String: Any] = ["uri": document.uri, "version": document.file.buffer.version]
        tell("textDocument/didChange", ["textDocument": item, "contentChanges": changes])
    }

    private func sendText(of document: Document) { send([["text": document.file.buffer.text]], of: document) }

    /// Before anything that depends on the changes.
    private func sendChanges() {
        sending?.cancel()
        sending = nil
        for id in unsent { documents[id].map(sendText) }
        unsent = []
    }

    private func saved(_ document: Document) {
        guard state == .ready, let withText = capabilities.savesWithText else { return }
        sendChanges()
        var parameters: [String: Any] = ["textDocument": ["uri": document.uri]]
        if withText { parameters["text"] = document.file.buffer.text }
        tell("textDocument/didSave", parameters)
    }

    /// After changes on disk to files that the server may have read.
    func filesChanged(_ paths: [String]) {
        guard state == .ready, !fileWatches.isEmpty, !paths.isEmpty else { return }
        let changes: [[String: Any]] = paths.map {
            // Changed or deleted. macOS doesn't say reliably whether a file is new.
            ["uri": Paths.uri($0), "type": FileManager.default.fileExists(atPath: $0) ? 2 : 3]
        }
        tell("workspace/didChangeWatchedFiles", ["changes": changes])
    }

    // MARK: - Questions

    public func can(_ feature: LanguageFeature) -> Bool { state == .ready && capabilities.features.contains(feature) }
    public var triggers: EditorTriggers { capabilities.triggers }

    /// Nil if the server can't answer, or if the text has changed meanwhile.
    private func ask(
        _ feature: LanguageFeature, _ method: String, _ file: OpenFile, _ parameters: [String: Any] = [:],
        limit: Duration? = nil
    ) async -> Any? {
        await exchange(feature, method, file, parameters, limit: limit)?.body["result"]
    }

    /// The answer to a search would be for an older text.
    public struct TextChanged: LocalizedError {
        public let errorDescription: String? = "The text has changed. Try again."
    }

    /// The same for a question that can take long, with the reason why there is no answer.
    private func search(
        _ feature: LanguageFeature, _ method: String, _ file: OpenFile, _ parameters: [String: Any]
    ) async throws -> Any? {
        let version = file.buffer.version
        guard let answer = await exchange(feature, method, file, parameters, isLong: true) else {
            try Task.checkCancellation()
            if can(feature), documents[file.id] != nil, file.buffer.version != version { throw TextChanged() }
            throw Problem("The language server has ended.")
        }
        if let error = answer.body["error"] as? [String: Any] {
            throw Problem(error["message"] as? String ?? "The language server failed.")
        }
        return answer.body["result"]
    }

    private func exchange(
        _ feature: LanguageFeature, _ method: String, _ file: OpenFile, _ parameters: [String: Any],
        limit: Duration? = nil, isLong: Bool = false
    ) async -> Message? {
        guard can(feature), let document = documents[file.id] else { return nil }
        sendChanges()
        let version = file.buffer.version
        let answer = await exchange(
            method, parameters.merging(["textDocument": ["uri": document.uri]]) { $1 }, about: file.id, limit: limit,
            isLong: isLong)
        // The file can change between the answer and now, be closed, or have another name.
        guard documents[file.id] != nil, isSame(document, file) else { return nil }
        return file.buffer.version == version && !Task.isCancelled ? answer : nil
    }

    public func expressionFunctions(in file: OpenFile, at position: EditorPosition, range: EditorRange?, query: String, scope: String) async -> EditorExpressionFunctions? {
        var parameters: [String: Any] = ["position": position.message, "query": query, "scope": scope]
        parameters["range"] = range?.message
        return EditorExpressionFunctions(await ask(.functions, "tinfold/expressionFunctions", file, parameters))
    }

    public func typeFunctions(in file: OpenFile, at position: EditorPosition, query: String, scope: String) async -> EditorExpressionFunctions? {
        let parameters: [String: Any] = ["position": position.message, "query": query, "scope": scope]
        return EditorExpressionFunctions(await ask(.typeFunctions, "tinfold/typeFunctions", file, parameters))
    }

    public func resolveSource(_ locator: EditorSourceLocator, in file: OpenFile) async -> EditorSource? {
        EditorSource(await ask(.functions, "tinfold/resolveSource", file,
            ["position": locator.position.message, "path": locator.path]))
    }

    public func hover(in file: OpenFile, at position: EditorPosition) async -> EditorHover? {
        EditorHover(await ask(.hover, "textDocument/hover", file, ["position": position.message]))
    }

    public func completions(
        in file: OpenFile, at position: EditorPosition, trigger: String?
    ) async -> EditorCompletions {
        let context: [String: Any] = trigger.map { ["triggerKind": 2, "triggerCharacter": $0] } ?? ["triggerKind": 1]
        return EditorCompletions(
            answer: await ask(
                .completion, "textDocument/completion", file, ["position": position.message, "context": context]))
    }

    public func signature(in file: OpenFile, at position: EditorPosition) async -> EditorSignature? {
        EditorSignature(await ask(.signature, "textDocument/signatureHelp", file, ["position": position.message]))
    }

    /// Nil if the server didn't answer in time or about this version.
    func formatting(of file: OpenFile, limit: Duration?) async -> [EditorEdit]? {
        let options: [String: Any] = ["tabSize": 4, "insertSpaces": true]
        let answer = await ask(.formatting, "textDocument/formatting", file, ["options": options], limit: limit)
        return answer is NSNull ? [] : EditorEdit.list(answer)
    }

    // MARK: - Navigation

    public func definitions(in file: OpenFile, at position: EditorPosition) async -> [FileLocation] {
        FileLocation.list(await ask(.definition, "textDocument/definition", file, ["position": position.message]))
    }

    public func typeDefinitions(in file: OpenFile, at position: EditorPosition) async -> [FileLocation] {
        FileLocation.list(await ask(.typeDefinition, "textDocument/typeDefinition", file, ["position": position.message]))
    }

    /// The code of the declaration of a name. With `definition`, also for locals, parameters and fields.
    func source(in file: OpenFile, at position: EditorPosition, definition: Bool) async -> EditorSource? {
        guard let request = capabilities.sourceRequest else { return nil }
        return EditorSource(
            await ask(.source, request, file, ["position": position.message, "definition": definition]))
    }

    public func symbols(in file: OpenFile) async -> [CodeSymbol] {
        CodeSymbol.list(await ask(.symbols, "textDocument/documentSymbol", file), in: file.path)
    }

    /// Symbols of all files.
    public func symbols(matching text: String) async -> [CodeSymbol] {
        guard can(.workspaceSymbols) else { return [] }
        sendChanges()
        return CodeSymbol.list(await ask("workspace/symbol", ["query": text]))
    }

    public func tokens(in file: OpenFile) async -> EditorTokens? {
        guard let answer = await ask(.tokens, "textDocument/semanticTokens/full", file) as? [String: Any],
            let data = answer["data"] as? [Int]
        else { return nil }
        return EditorTokens(types: capabilities.tokenTypes, data: data)
    }

    // MARK: - Searches in all files

    /// All uses of a name, with its declaration.
    public func references(in file: OpenFile, at position: EditorPosition) async throws -> [FileLocation] {
        let parameters: [String: Any] = ["position": position.message, "context": ["includeDeclaration": true]]
        return FileLocation.list(try await search(.references, "textDocument/references", file, parameters))
    }

    func rename(in file: OpenFile, at position: EditorPosition, to name: String) async throws -> WorkspaceEdit {
        let parameters: [String: Any] = ["position": position.message, "newName": name]
        return try WorkspaceEdit(try await search(.rename, "textDocument/rename", file, parameters))
    }

    // MARK: - Code actions

    /// The actions for the problems at a position, or else for those on its line.
    public func actions(in file: OpenFile, at position: EditorPosition) async -> [CodeAction] {
        let items = (reports[file.path]?.items ?? []).compactMap { item in
            (item["range"] as? [String: Any]).flatMap(EditorRange.init).map { (item: item, range: $0) }
        }
        let onLine = items.filter { $0.range.start.line <= position.line && position.line <= $0.range.end.line }
        let here = onLine.filter { $0.range.start <= position && position <= $0.range.end }
        let problems = here.isEmpty ? onLine : here
        let range = here.isEmpty ? onLine.first?.range : nil
        let parameters: [String: Any] = [
            "range": (range ?? EditorRange(start: position, end: position)).message,
            "context": ["diagnostics": problems.map(\.item), "triggerKind": 1],
        ]
        return CodeAction.list(
            await ask(.actions, "textDocument/codeAction", file, parameters), resolves: capabilities.resolvesActions)
    }

    /// The edit of an action, which the server can make late.
    func edit(of action: CodeAction) async throws -> WorkspaceEdit {
        if action.hasEdit { return try WorkspaceEdit(action.item["edit"]) }
        let answer = await ask("codeAction/resolve", action.item) as? [String: Any]
        guard let answer, let edit = answer["edit"], !CodeAction.has("command", answer) else { throw Problem("The language server has no edit for this.") }
        return try WorkspaceEdit(edit)
    }
}
