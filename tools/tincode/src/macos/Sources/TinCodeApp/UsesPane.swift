import EditorModels
import SwiftUI
import TinCodeCore
import TinCodeKit

/// A search for places in all files, such as the references of a name.
@MainActor @Observable final class UseSearch {
    enum State {
        case running
        case found([FileMatches])
        case failed(String)
    }

    let title: String
    let server: LanguageServer
    fileprivate(set) var state = State.running
    @ObservationIgnored fileprivate let find: () async throws -> [FileLocation]
    @ObservationIgnored fileprivate var task: Task<Void, Never>?

    init(title: String, server: LanguageServer, find: @escaping () async throws -> [FileLocation]) {
        self.title = title
        self.server = server
        self.find = find
    }

    var count: Int { if case .found(let files) = state { files.reduce(0) { $0 + $1.matches.count } } else { 0 } }

    var isRunning: Bool { if case .running = state { true } else { false } }

    func stop() {
        task?.cancel()
        if case .running = state { state = .failed("Stopped.") }
    }
}

extension WindowModel {
    func findReferences(in file: OpenFile) async {
        await editor.flush()
        guard workspace.selected === file, let server = workspace.languages.server(of: file) else { return }
        let position = cursor, name = file.buffer.wordAtCursor
        showUses(UseSearch(title: "References of \(name)", server: server) {
            while true {
                do { return try await server.references(in: file, at: position) } catch let change as LanguageServer.TextChanged {
                    // The reader may be typing more. An edit above the name can move it, and then the reader must ask.
                    try await Task.sleep(for: .milliseconds(300))
                    if file.buffer.word(at: position) != name { throw change }
                }
            }
        })
    }

    /// Starts a search and shows its pane.
    func showUses(_ search: UseSearch) {
        uses?.stop()
        uses = search
        openUses()
        search.task = Task { [weak self] in
            do {
                let found = try await search.find()
                let files = await self?.workspace.matches(of: found) ?? []
                if !Task.isCancelled { search.state = .found(files) }
            } catch { if !Task.isCancelled { search.state = .failed(error.localizedDescription) } }
        }
    }

    /// Shows the pane of the last search again.
    func openUses() {
        drawer = .uses
        pane = .uses
    }

    func closeUses() {
        uses?.stop()
        uses = nil
        closeDrawer()
    }
}

struct UsesPane: View {
    let model: WindowModel
    let search: UseSearch
    @State private var selection: String?
    @FocusState private var hasFocus: Bool

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Text(search.title).font(.headline).lineLimit(1)
                if search.count > 0 { Text("\(search.count)").monospacedDigit().foregroundStyle(Ink.secondary) }
                Keycap(keys: AppCommand.references.keys)
                Spacer()
                Button { model.closeUses() } label: {
                    HStack(spacing: 6) {
                        Text(search.isRunning ? "Stop" : "Close")
                        Keycap(keys: "Esc")
                    }
                }
            }.padding(.horizontal, 12).frame(height: 32)
            Divider().overlay(Ink.border)
            content.focusable().focusEffectDisabled().focused($hasFocus)
        }
        .background(Ink.surface)
        .onExitCommand { model.closeUses() }
        .onAppear { hasFocus = model.pane == .uses }
        .onChange(of: model.pane) { _, pane in hasFocus = pane == .uses }
    }

    @ViewBuilder private var content: some View {
        switch search.state {
        case .running: note(search.server.progress ?? "Searching…")
        case .failed(let reason): note(reason)
        case .found(let files) where files.isEmpty: note("Nothing found")
        case .found(let files):
            MatchList(model: model, files: files, selection: $selection) { path, match in
                Task { await model.open(FileLocation(path: path, range: match.range), from: search.server) }
            }.onAppear { if selection == nil { selection = MatchList.id(files[0], 0) } }
        }
    }

    private func note(_ text: String) -> some View {
        Text(text).monospacedDigit().foregroundStyle(Ink.secondary).textSelection(.enabled)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

/// Places by file, with their lines.
struct MatchList: View {
    let model: WindowModel
    let files: [FileMatches]
    @Binding var selection: String?
    /// Nil if the places are only to look at.
    var open: ((String, FileMatches.Match) -> Void)?

    static func id(_ file: FileMatches, _ index: Int) -> String { "\(file.path):\(index)" }

    var body: some View {
        List(selection: $selection) {
            ForEach(files) { file in
                Section("\(model.shortPath(file.path))  \(file.matches.count)") {
                    ForEach(Array(file.matches.enumerated()), id: \.offset) { index, match in
                        HStack(alignment: .firstTextBaseline, spacing: 12) {
                            Text("\(match.range.start.line + 1)").monospacedDigit().foregroundStyle(Ink.secondary)
                                .frame(width: 48, alignment: .trailing)
                            Text(match.line).monospaced().lineLimit(1)
                        }.tag(Self.id(file, index))
                    }
                }
            }.listRowSeparator(.hidden)
        }
        .listStyle(.sidebar).scrollContentBackground(.hidden)
        .contextMenu(forSelectionType: String.self) { _ in } primaryAction: { choose($0.first) }
        .onKeyPress(.return) {
            if open == nil { return .ignored }
            choose(selection)
            return .handled
        }
    }

    private func choose(_ id: String?) {
        guard let open else { return }
        for file in files {
            for (index, match) in file.matches.enumerated() where Self.id(file, index) == id { return open(file.path, match) }
        }
    }
}
