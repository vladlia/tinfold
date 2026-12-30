import AppKit
import EditorModels
import SwiftUI
import WebKit

/// A sheet with a read-only editor. It is as large as the code, up to most of the screen.
public struct SourceView: View {
    let browser: SourceBrowser
    @Environment(\.interfaceScale) private var scale
    @Environment(\.showsHotKeys) private var showsHotKeys

    public init(browser: SourceBrowser) { self.browser = browser }

    public var body: some View {
        let screen = (NSApp.mainWindow?.screen ?? .main)?.visibleFrame.size ?? CGSize(width: 1200, height: 800)
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                SheetButton(title: "Back", command: .back) { browser.go(-1) }.disabled(!browser.canGoBack)
                SheetButton(title: "Forward", command: .forward) { browser.go(1) }
                    .disabled(!browser.canGoForward)
                VStack(alignment: .leading, spacing: 2) {
                    Text(browser.page.name).font(Ink.heading(18)).lineLimit(1)
                    Text(browser.page.place).font(.caption).foregroundStyle(Ink.secondary).lineLimit(1)
                        .truncationMode(.middle)
                }.padding(.leading, 6)
                Spacer(minLength: 12)
                SheetButton(title: "Module", command: .module) { browser.openModule() }
                    .disabled(browser.page.isModule)
                    .help("Show the whole module")
                SheetButton(title: "Copy", command: .copy) {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(browser.page.code, forType: .string)
                }
                if let open = browser.openInEditor {
                    SheetButton(title: "Open", command: .open, action: open).help("Open the file at this place")
                }
                // The editor handles Escape, because it can first end a search or a selection.
                Button {
                    browser.close()
                } label: {
                    HStack(spacing: 6) {
                        Text("Done")
                        Keycap(command: SheetCommand.done)
                    }
                }
            }.padding(.horizontal, 16).padding(.vertical, 12)
            Divider().overlay(Ink.border)
            SourceEditor(browser: browser, page: browser.page, vim: browser.host.vim)
                .frame(
                    width: min(browser.size.width, screen.width * 0.85 / scale),
                    height: min(browser.size.height, screen.height * 0.75 / scale))
            if showsHotKeys {
                Divider().overlay(Ink.border)
                Text(hints).font(.caption).foregroundStyle(Ink.secondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 16).padding(.vertical, 7)
            }
        }.background(Ink.canvas).onExitCommand { browser.close() }
    }

    private var hints: String {
        [PeekCommand.typeInfo, .definition, .showSource].map { "\($0.keys) \($0.label)" }.joined(separator: "     ")
    }
}

/// Commands of the popup's page. An app's editor uses the same shortcuts for them.
public enum PeekCommand: String, CaseIterable, Shortcut {
    case functions = "⌃⌘I"
    case typeInfo = "⌘I"
    case showSource = "⌥⌘I"
    case definition = "⌃⌘J"
    case find = "⌘F"

    public var label: String {
        switch self {
        case .functions: "Functions for Expression"
        case .typeInfo: "Type info"
        case .showSource: "Source"
        case .definition: "Definition"
        case .find: "Find"
        }
    }

    fileprivate var script: String {
        switch self {
        case .functions: "triggerEditorExpressionFunctions()"
        case .typeInfo: "triggerEditorTypeInfo()"
        case .showSource: "findEditorSource(false)"
        case .definition: "findEditorSource(true)"
        case .find: "pressEditorKey('f')"
        }
    }
}

/// Passes the shortcuts that work in the popup to its page.
final class SourceWebView: WKWebView {
    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        guard let command = PeekCommand(event: event) else {
            return super.performKeyEquivalent(with: event)
        }
        evaluateJavaScript("window.\(command.script); 0")
        return true
    }
}

struct SourceEditor: NSViewRepresentable {
    let browser: SourceBrowser
    let page: SourcePage
    let vim: Bool

    func makeCoordinator() -> Coordinator { Coordinator(browser) }

    func makeNSView(context: Context) -> SourceWebView {
        let config = WKWebViewConfiguration()
        config.userContentController.add(context.coordinator, name: "editor")
        let web = SourceWebView(frame: .zero, configuration: config)
        web.setValue(false, forKey: "drawsBackground")
        web.navigationDelegate = context.coordinator
        context.coordinator.web = web
        context.coordinator.appearance.apply(context.environment, to: web)
        EditorPageView.loadPage(in: web)
        return web
    }

    func updateNSView(_ web: SourceWebView, context: Context) {
        context.coordinator.appearance.apply(context.environment, to: web)
        context.coordinator.show(page)
    }

    static func dismantleNSView(_ web: SourceWebView, coordinator: Coordinator) {
        web.configuration.userContentController.removeScriptMessageHandler(forName: "editor")
    }

    @MainActor final class Coordinator: NSObject, WKNavigationDelegate, WKScriptMessageHandler {
        let browser: SourceBrowser
        var appearance = EditorAppearance()
        weak var web: SourceWebView?
        private var ready = false
        private var shown: UUID?
        private var functionsTask: Task<Void, Never>?
        private var hoverTask: Task<Void, Never>?
        private var sourceTask: Task<Void, Never>?

        init(_ browser: SourceBrowser) { self.browser = browser }

        func webView(_ web: WKWebView, didFinish navigation: WKNavigation!) {
            ready = true
            show(browser.page)
        }

        func show(_ page: SourcePage) {
            guard ready, shown != page.id, let web else { return }
            shown = page.id
            web.window?.makeFirstResponder(web)
            call(
                "showSourcePage(page)",
                [
                    "page": [
                        "code": page.code, "language": page.document.language,
                        "line": page.cursor.line, "character": page.cursor.character,
                        "scroll": page.scroll ?? NSNull(), "first": page.start.line,
                        "vim": browser.host.vim, "id": page.id.uuidString,
                    ] as [String: Any]
                ])
        }

        private func call(_ script: String, _ arguments: [String: Any]) {
            web?.callAsyncJavaScript(script, arguments: arguments, in: nil, in: .page, completionHandler: nil)
        }

        func userContentController(
            _ controller: WKUserContentController, didReceive message: WKScriptMessage
        ) {
            // The page can still send messages about the code it showed before.
            guard let data = message.body as? [String: Any], data["doc"] as? String == browser.page.id.uuidString
            else { return }
            if let place = data["readerPlace"] as? [String: Any], let line = place["line"] as? Int,
                let character = place["character"] as? Int, let scroll = place["scroll"] as? Double
            {
                browser.remember(
                    cursor: EditorPosition(line: line, character: character), scroll: scroll,
                    height: place["height"] as? Double)
            } else if let choice = data["functionScope"] as? String {
                FunctionScopes().select(choice, for: browser.page.document.file)
            } else if let question = Question(data["functions"]) {
                let scope = question.scope ?? FunctionScopes().choice(for: browser.page.document.file)
                functionsTask?.cancel()
                let page = browser.page
                functionsTask = Task {
                    func full(_ p: EditorPosition) -> EditorPosition {
                        page.filePosition(line: p.line, character: p.character)
                    }
                    let range = question.range.map { EditorRange(start: full($0.start), end: full($0.end)) }
                    let info = await browser.host.expressionFunctions(
                        in: page.document, at: full(question.position), range: range, query: question.query, scope: scope)
                    guard browser.page.id == page.id, !Task.isCancelled else { return }
                    call("resolveEditorFunctions(id, info, scope)", ["id": question.id, "scope": scope, "info": info?.bridgePayload ?? NSNull()])
                }
            } else if let question = Question(data["hover"]) {
                hoverTask?.cancel()
                let page = browser.page.id
                hoverTask = Task {
                    var info = await browser.hover(at: question.position)
                    if browser.page.id != page { info = nil }
                    call("resolveEditorHover(id, info)", ["id": question.id, "info": info?.bridgePayload ?? NSNull()])
                }
            } else if let request = SourceRequest(data["source"], code: browser.page.code) {
                sourceTask?.cancel()
                sourceTask = Task {
                    if await !browser.open(request) {
                        call("showNoSource(definition)", ["definition": request.definition])
                    }
                }
            } else if let offset = data["go"] as? Int {
                browser.go(offset)
            } else if data["close"] != nil {
                browser.close()
            }
        }
    }
}
