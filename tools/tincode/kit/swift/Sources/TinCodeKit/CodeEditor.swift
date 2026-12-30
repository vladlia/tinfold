import EditorModels
import SwiftUI
import WebKit

public struct CodeEditor: View {
    let host: any CodeEditorHost

    public init(host: any CodeEditorHost) { self.host = host }

    public var body: some View {
        // The page belongs to one host, so another host gets a new one.
        EditorPageView(
            host: host, vim: host.vim,
            gitHunksRevision: host.gitHunksRevision, diffView: host.diffView
        ).id(ObjectIdentifier(host))
    }
}

/// Keep the current editor and any page loaded later in sync with SwiftUI.
@MainActor struct EditorAppearance {
    private var scheme: ColorScheme?
    private var showsHotKeys = true

    mutating func apply(_ environment: EnvironmentValues, to web: WKWebView) {
        let scheme = environment.colorScheme, showsHotKeys = environment.showsHotKeys
        guard self.scheme != scheme || self.showsHotKeys != showsHotKeys else { return }
        self.scheme = scheme
        self.showsHotKeys = showsHotKeys
        let script = "document.documentElement.dataset.theme = '\(scheme == .light ? "light" : "dark")'"
            + ";document.documentElement.toggleAttribute('data-hide-hotkeys', \(!showsHotKeys))"
        let content = web.configuration.userContentController
        content.removeAllUserScripts()
        content.addUserScript(
            WKUserScript(source: script, injectionTime: .atDocumentStart, forMainFrameOnly: true))
        web.evaluateJavaScript(script)
        NSAppearance(named: scheme == .light ? .aqua : .darkAqua)?.performAsCurrentDrawingAppearance {
            web.layer?.backgroundColor = NSColor(Ink.canvas).cgColor
        }
    }
}

struct EditorPageView: NSViewRepresentable {
    let host: any CodeEditorHost
    let vim: Bool
    let gitHunksRevision: Int
    let diffView: EditorDiffView
    func makeCoordinator() -> Coordinator { Coordinator(host) }

    func makeNSView(context: Context) -> WKWebView {
        let config = WKWebViewConfiguration()
        config.userContentController.add(context.coordinator, name: "editor")
        let web = EditorWebView(frame: .zero, configuration: config)
        web.setValue(false, forKey: "drawsBackground")
        web.wantsLayer = true
        web.navigationDelegate = context.coordinator
        context.coordinator.webView = web
        host.editor.web = web
        host.editor.page = context.coordinator
        context.coordinator.appearance.apply(context.environment, to: web)
        Self.loadPage(in: web)
        return web
    }

    /// A signed app has the page in its own resources, and a test run has it in the package's.
    static func loadPage(in web: WKWebView) {
        if let url = Bundle.main.url(
            forResource: "editor", withExtension: "html", subdirectory: "WebRuntime")
            ?? Bundle.module.url(forResource: "editor", withExtension: "html", subdirectory: "WebRuntime")
        {
            web.loadFileURL(url, allowingReadAccessTo: url.deletingLastPathComponent())
        }
    }

    func updateNSView(_ web: WKWebView, context: Context) {
        let coordinator = context.coordinator
        coordinator.appearance.apply(context.environment, to: web)
        coordinator.update(web, vim: vim)
    }

    static func dismantleNSView(_ web: WKWebView, coordinator: Coordinator) {
        coordinator.cancelRequests()
        web.configuration.userContentController.removeScriptMessageHandler(forName: "editor")
    }

    @MainActor final class Coordinator: NSObject, WKNavigationDelegate, WKScriptMessageHandler {
        private let host: any CodeEditorHost
        fileprivate var appearance = EditorAppearance()
        /// The ID of the text that the page shows.
        private var revision: UUID?
        /// The texts that the page has.
        private var buffers: [UUID: TextBuffer] = [:]
        weak var webView: WKWebView?
        private var completionTask: Task<Void, Never>?
        private var functionsTask: Task<Void, Never>?
        private var hoverTask: Task<Void, Never>?
        private var signatureTask: Task<Void, Never>?
        private var sourceTask: Task<Void, Never>?
        private var tokensTask: Task<Void, Never>?
        private var tokensKey: AnyHashable?
        private(set) var isReady = false
        private var rendered: AnyHashable?
        private var mode: Bool
        private var lastDiagnostics: [EditorDiagnostic] = []
        private var diagnosticsRevision = 0
        private var triggers: EditorTriggers?
        /// Where to go in a text that isn't on screen yet.
        private var destination: (buffer: UUID, position: EditorPosition, height: Double?)?
        private var errorKeys: String?
        private var lastGitHunksRevision = -1
        private var lastGitDiffView: EditorDiffView?

        init(_ host: any CodeEditorHost) {
            self.host = host
            mode = host.vim
        }

        func shows(_ buffer: TextBuffer) -> Bool { buffers[buffer.id] === buffer }

        // MARK: - To the page

        func update(_ web: WKWebView, vim: Bool) {
            // Read before the page is ready too, so that SwiftUI updates the view when one of them changes.
            let current = host.revision, key = host.decorationKey
            let diagnostics = host.activeDiagnostics, keys = host.errorTipKeys, open = host.openBuffers
            let received = host.diagnosticsRevision, characters = host.triggers, tokens = host.tokensKey
            let gitEnabled = host.gitEnabled, gitHunksRev = host.gitHunksRevision, gitDiff = host.diffView
            guard isReady else { return }
            showErrorKeys(keys, in: web)
            if triggers != characters {
                triggers = characters
                call("setEditorTriggers(triggers)", ["triggers": characters?.bridgePayload ?? NSNull()], in: web)
            }
            if revision != current {
                rendered = key
                // Otherwise the page asks for the tokens of a text that has none.
                if tokens == nil { showTokens(nil, in: web) }
                show(in: web, vim: vim) { [weak self] _ in self?.focusIfActive(web) }
                showTokens(tokens, in: web)
                if gitEnabled { syncGit(in: web, hunksRevision: gitHunksRev, diffView: gitDiff) }
                return
            }
            showTokens(tokens, in: web)
            if !open.isSuperset(of: buffers.keys) {
                buffers = buffers.filter { open.contains($0.key) }
                call("keepEditors(open)", ["open": buffers.keys.map(\.uuidString)], in: web)
            }
            if rendered != key {
                rendered = key
                call("debugEditor(data)", ["data": host.decorations], in: web)
            }
            if lastDiagnostics != diagnostics || diagnosticsRevision != received {
                lastDiagnostics = diagnostics
                diagnosticsRevision = received
                call("setEditorDiagnostics(diags)", ["diags": EditorDiagnostic.bridgePayload(diagnostics)], in: web) {
                    [weak self] _ in self?.focusIfActive(web)
                }
            }
            if gitEnabled {
                syncGit(in: web, hunksRevision: gitHunksRev, diffView: gitDiff)
            }
            guard mode != vim else { return }
            mode = vim
            web.evaluateJavaScript("window.setVim?.(\(vim))")
        }

        private func call(
            _ script: String, _ arguments: [String: Any], in web: WKWebView,
            done: (@MainActor (Result<Any, Error>) -> Void)? = nil
        ) {
            web.callAsyncJavaScript(script, arguments: arguments, in: nil, in: .page, completionHandler: done)
        }

        /// An answer must not reach a page or a host that has moved on.
        func cancelRequests() {
            completionTask?.cancel()
            hoverTask?.cancel()
            signatureTask?.cancel()
            sourceTask?.cancel()
            functionsTask?.cancel()
            tokensTask?.cancel()
        }

        private func showTokens(_ key: AnyHashable?, in web: WKWebView) {
            guard tokensKey != key else { return }
            tokensKey = key
            call("setEditorTokens(isOn)", ["isOn": key != nil], in: web)
        }

        func move(to position: EditorPosition, height: Double?, in buffer: TextBuffer) {
            guard isReady, revision == buffer.id, let webView else {
                return destination = (buffer.id, position, height)
            }
            call(
                "moveEditorCursor(line, character, height)",
                ["line": position.line, "character": position.character, "height": height ?? NSNull()], in: webView)
        }

        /// Gives the page a text that isn't on screen, so that an edit of it can be undone later.
        func add(_ buffer: TextBuffer) {
            guard !shows(buffer), let webView else { return }
            buffers[buffer.id] = buffer
            call("addEditor(page)", ["page": page(of: buffer, vim: mode)], in: webView)
        }

        private func page(of buffer: TextBuffer, vim: Bool) -> [String: Any] {
            [
                "id": buffer.id.uuidString, "vim": vim, "text": buffer.text, "version": buffer.version,
                "language": buffer.language, "cursor": buffer.place.cursor, "scroll": buffer.place.scroll,
                "gitEnabled": host.gitEnabled,
            ]
        }

        private func show(
            in web: WKWebView, vim: Bool, done: (@MainActor (Result<Any, Error>) -> Void)? = nil
        ) {
            cancelRequests()
            let id = host.revision, open = host.openBuffers.union([id])
            let known = buffers[id], buffer = known ?? host.buffer
            buffers = buffers.filter { open.contains($0.key) }
            buffers[id] = buffer
            revision = id
            mode = vim
            lastDiagnostics = host.activeDiagnostics
            diagnosticsRevision = host.diagnosticsRevision
            var page = known == nil ? page(of: buffer, vim: vim) : ["id": id.uuidString, "vim": vim]
            page["open"] = open.map(\.uuidString)
            page["navigates"] = host.navigates
            page["vimCommands"] = host.vimCommands.map(\.rawValue).sorted()
            page["gitEnabled"] = host.gitEnabled
            lastGitHunksRevision = -1
            lastGitDiffView = nil
            if let destination, destination.buffer == id {
                let position = destination.position
                page["position"] = [position.line, position.character, destination.height ?? NSNull()] as [Any]
                self.destination = nil
            }
            call(
                "showEditor(page);debugEditor(data);setEditorDiagnostics(diags)",
                [
                    "page": page, "data": host.decorations,
                    "diags": EditorDiagnostic.bridgePayload(lastDiagnostics),
                ], in: web, done: done)
        }

        private func syncGit(in web: WKWebView, hunksRevision: Int, diffView: EditorDiffView) {
            let docID = host.revision.uuidString
            if lastGitHunksRevision != hunksRevision {
                lastGitHunksRevision = hunksRevision
                let hunksPayload = host.gitHunks.map(\.bridgePayload)
                let revPayload: Any = host.gitDiffRevision?.bridgePayload ?? NSNull()
                call(
                    "setEditorGitHunks(id, hunks, revision)",
                    ["id": docID, "hunks": hunksPayload, "revision": revPayload], in: web)
            }
            if lastGitDiffView != diffView {
                lastGitDiffView = diffView
                call("setEditorDiffView(id, diff)", ["id": docID, "diff": diffView.bridgePayload], in: web)
            }
        }

        private func showErrorKeys(_ keys: String, in web: WKWebView) {
            guard errorKeys != keys else { return }
            errorKeys = keys
            call("setErrorTipKeys(keys)", ["keys": keys], in: web)
        }

        private func focusIfActive(_ web: WKWebView) {
            guard host.editorIsActive else { return }
            web.window?.makeFirstResponder(web)
            web.evaluateJavaScript("document.querySelector('.cm-content')?.focus()")
        }

        func webView(_ web: WKWebView, didFinish navigation: WKNavigation!) {
            rendered = host.decorationKey
            show(in: web, vim: host.vim) { [weak self] in self?.started(web, $0) }
        }

        private func started(_ web: WKWebView, _ result: Result<Any, Error>) {
            if case .failure(let error) = result { host.editorFailed(error) }
            isReady = true
            // The app can have moved on while the page started.
            update(web, vim: host.vim)
            // A button can have the focus by now, because the page loads after the window opens.
            if web.window?.attachedSheet == nil { focusIfActive(web) }
        }

        /// The buffers still have the texts, without their undo history.
        func webViewWebContentProcessDidTerminate(_ web: WKWebView) {
            cancelRequests()
            isReady = false
            buffers = [:]
            errorKeys = nil
            triggers = nil
            tokensKey = nil
            lastGitHunksRevision = -1
            lastGitDiffView = nil
            EditorPageView.loadPage(in: web)
        }

        // MARK: - From the page

        func userContentController(
            _ controller: WKUserContentController, didReceive message: WKScriptMessage
        ) {
            guard let data = message.body as? [String: Any],
                let id = (data["doc"] as? String).flatMap(UUID.init(uuidString:)), let buffer = buffers[id]
            else { return }
            // An edit belongs to its text, even if the app shows another one by now.
            if let place = TextBuffer.Place(data["place"]) { buffer.place = place }
            if let edit = TextBuffer.Edit(data["edit"]) {
                guard buffer.apply(edit) else { return reload(id) }
                return host.editorChanged(buffer, reloaded: edit.isReload)
            }
            guard id == host.revision else { return }
            if data["place"] != nil {
                host.editorMoved(in: buffer)
            } else if let mode = data["vimMode"] {
                host.editorChangedMode(mode as? String)
            } else if data["focus"] != nil {
                host.editorGotFocus()
            } else if let question = Question(data["complete"]) {
                complete(question, buffer)
            } else if let choice = data["functionScope"] as? String {
                FunctionScopes().select(choice, for: host.functionScopeKey)
            } else if let question = Question(data["functions"]) {
                let scope = question.scope ?? FunctionScopes().choice(for: host.functionScopeKey)
                functionsTask?.cancel()
                functionsTask = answer(question, buffer, "resolveEditorFunctions(id, info, scope)") {
                    let info = question.kind == "type"
                        ? await $0.host.typeFunctions(in: buffer, at: question.position, query: question.query, scope: scope)
                        : await $0.host.expressionFunctions(
                            in: buffer, at: question.position, range: question.range, query: question.query, scope: scope)
                    return ["info": info?.bridgePayload ?? NSNull(), "scope": scope]
                }
            } else if let question = Question(data["hover"]) {
                hover(question, buffer)
            } else if let question = Question(data["signature"]) {
                showSignature(question, buffer)
            } else if let line = data["breakpoint"] as? Int {
                host.toggleBreakpoint(line: line)
            } else if let request = SourceRequest(data["source"], code: buffer.text) {
                showSource(request, buffer)
            } else if let question = data["tokens"] as? [String: Any], let version = question["version"] as? Int {
                showTokens(of: buffer, version)
            } else if let offset = data["go"] as? Int {
                host.go(offset)
            } else if let raw = data["vimCommand"] as? String, let command = EditorVimCommand(rawValue: raw) {
                host.handleVimCommand(command)
            } else if let rejected = data["vimRejected"] as? String {
                host.vimCommandRejected(rejected)
            } else if host.gitEnabled, let gitAction = data["gitAction"] as? [String: Any],
                let action = gitAction["action"] as? String
            {
                handleGitAction(action, payload: gitAction)
            }
        }

        private func handleGitAction(_ action: String, payload: [String: Any]) {
            switch action {
            case "stageHunk":
                if let hunkID = payload["hunkID"] as? String,
                    let rev = (payload["revision"] as? [String: Any]).flatMap(GitDiffRevision.init(bridge:))
                {
                    host.stageGitHunk(id: hunkID, revision: rev)
                }
            case "unstageHunk":
                if let hunkID = payload["hunkID"] as? String,
                    let rev = (payload["revision"] as? [String: Any]).flatMap(GitDiffRevision.init(bridge:))
                {
                    host.unstageGitHunk(id: hunkID, revision: rev)
                }
            case "fullDiff":
                host.openFullDiff()
            default:
                break
            }
        }

        /// The two copies of a text differ, so the page gets the app's again.
        private func reload(_ id: UUID) {
            buffers[id] = nil
            guard id == revision, let webView else { return }
            show(in: webView, vim: mode)
        }

        /// Whether an answer still belongs to the text on screen.
        private var isCurrent: Bool { !Task.isCancelled && revision == host.revision }

        /// Gives the page an answer about the version of the text that it asked about.
        private func answer(
            _ question: Question, _ buffer: TextBuffer, _ script: String,
            _ find: @escaping @MainActor (Coordinator) async -> [String: Any]
        ) -> Task<Void, Never> {
            Task { [weak self] in
                guard let self, isCurrent, question.version == buffer.version else { return }
                let found = await find(self)
                guard isCurrent, let webView else { return }
                call(script, found.merging(["id": question.id]) { $1 }, in: webView)
            }
        }

        private func complete(_ question: Question, _ buffer: TextBuffer) {
            completionTask?.cancel()
            completionTask = answer(question, buffer, "resolveEditorCompletion(id, items, isIncomplete)") {
                let found = await $0.host.completions(in: buffer, at: question.position, trigger: question.trigger)
                return ["items": EditorCompletion.bridgePayload(found.items), "isIncomplete": found.isIncomplete]
            }
        }

        private func hover(_ question: Question, _ buffer: TextBuffer) {
            hoverTask?.cancel()
            hoverTask = answer(question, buffer, "resolveEditorHover(id, info)") {
                ["info": await $0.host.hover(in: buffer, at: question.position)?.bridgePayload ?? NSNull()]
            }
        }

        private func showSignature(_ question: Question, _ buffer: TextBuffer) {
            signatureTask?.cancel()
            signatureTask = answer(question, buffer, "resolveEditorSignature(id, info)") {
                ["info": await $0.host.signature(in: buffer, at: question.position)?.bridgePayload ?? NSNull()]
            }
        }

        private func showSource(_ request: SourceRequest, _ buffer: TextBuffer) {
            sourceTask?.cancel()
            functionsTask?.cancel()
            let version = buffer.version
            sourceTask = Task { [weak self] in
                guard let self, isCurrent, await !host.show(request, in: buffer) else { return }
                // An edit makes the answer useless, but doesn't mean that there is nothing.
                guard isCurrent, buffer.version == version, let webView else { return }
                _ = try? await webView.evaluateJavaScript("window.showNoSource?.(\(request.definition))")
            }
        }

        private func showTokens(of buffer: TextBuffer, _ version: Int) {
            tokensTask?.cancel()
            tokensTask = Task { [weak self] in
                guard let self, isCurrent, buffer.version == version else { return }
                // Old colors are better than none, if the server only failed to answer in time.
                guard let tokens = await host.tokens(in: buffer), isCurrent, let webView else { return }
                call(
                    "resolveEditorTokens(id, version, types, data)",
                    [
                        "id": buffer.id.uuidString, "version": version, "types": tokens.types, "data": tokens.data,
                    ], in: webView)
            }
        }
    }
}

/// A question from the page about a position. The page waits for the answer with the same ID.
struct Question {
    let id: Int
    /// The version of the text. Nil in the source popup, whose text doesn't change.
    let version: Int?
    let position: EditorPosition
    /// The character that led to the question, if one did.
    let trigger: String?
    let range: EditorRange?
    let query: String
    let scope: String?
    let kind: String?

    init?(_ message: Any?) {
        guard let message = message as? [String: Any], let id = message["id"] as? Int,
            let line = message["line"] as? Int, let character = message["character"] as? Int
        else { return nil }
        self.id = id
        version = message["version"] as? Int
        range = (message["range"] as? [String: Any]).flatMap(EditorRange.init)
        query = message["query"] as? String ?? ""
        scope = message["scope"] as? String
        kind = message["kind"] as? String
        trigger = message["trigger"] as? String
        position = EditorPosition(line: line, character: character)
    }
}
