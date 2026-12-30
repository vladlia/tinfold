import EditorModels
import SwiftUI
import TinCodeCore
import TinCodeKit

/// A list that the reader narrows by typing. It is above the editor.
@MainActor @Observable final class PickerModel {
    struct Item {
        let title: String
        var details = ""
        var icon = "circle"
        /// How far the title is indented.
        var depth = 0
        let choose: () async -> Void
    }

    let title: String
    let command: AppCommand
    var query = "" { didSet { if query != oldValue { search() } } }
    private(set) var items: [Item] = []
    /// Whether the list belongs to an older query.
    private(set) var isSearching = false
    var selection = 0
    /// What to do with the list of the present query, if the reader pressed Return before it came.
    @ObservationIgnored fileprivate var afterSearch: (() -> Void)?
    @ObservationIgnored private let find: (String) async -> [Item]
    @ObservationIgnored private let onStop: (() -> Void)?
    @ObservationIgnored private var task: Task<Void, Never>?

    init(
        title: String, command: AppCommand, initialQuery: String = "",
        onStop: (() -> Void)? = nil, find: @escaping (String) async -> [Item]
    ) {
        self.title = title
        self.command = command
        self.onStop = onStop
        self.find = find
        self.query = initialQuery
        search()
    }

    private func search() {
        task?.cancel()
        afterSearch = nil
        isSearching = true
        task = Task { [weak self, query, find] in
            let found = await find(query)
            guard let self, !Task.isCancelled else { return }
            items = found
            selection = 0
            isSearching = false
            afterSearch?()
        }
    }

    static func matches<Input: Sendable, T: Sendable>(
        in files: Task<Input, Never>, find: @escaping @Sendable (Input) -> [T]
    ) async -> [T] {
        let all = await files.value
        guard !Task.isCancelled else { return [] }
        let worker = Task.detached { find(all) }
        let matches = await withTaskCancellationHandler {
            await worker.value
        } onCancel: {
            worker.cancel()
        }
        return Task.isCancelled ? [] : matches
    }

    func step(_ offset: Int) {
        if !items.isEmpty { selection = (selection + offset + items.count) % items.count }
    }

    func stop() {
        task?.cancel()
        onStop?()
    }
}

extension WindowModel {
    func closePicker() {
        picker?.stop()
        picker = nil
        focusEditor()
    }

    /// Waits for the list of the present query.
    func choose(_ index: Int) {
        guard let picker else { return }
        if picker.isSearching { return picker.afterSearch = { [weak self] in self?.choose(0) } }
        guard picker.items.indices.contains(index) else { return }
        choose(picker.items[index])
    }

    /// An item that the reader sees, even if a newer list is on its way.
    func choose(_ item: PickerModel.Item) {
        closePicker()
        Task { await item.choose() }
    }

    func showFindInFiles(initialQuery: String = "") {
        let files = Task { await workspace.searchFiles() }
        picker = PickerModel(
            title: "Find in Files", command: .findInFiles, initialQuery: initialQuery,
            onStop: { files.cancel() }
        ) { [weak self] query in
            guard !query.isEmpty else { return [] }
            let matched = await PickerModel.matches(in: files) { all in
                TextSearch.search(query, in: all.files, unsaved: all.unsaved)
            }
            return matched.map { match in
                .init(
                    title: match.lineText, details: "\(match.relative):\(match.line + 1)",
                    icon: "magnifyingglass"
                ) { [weak self] in
                    await self?.jump {
                        try await self?.workspace.open(match)
                    }
                }
            }
        }
    }

    func showQuickOpen(initialQuery: String = "") {
        let files = Task { await workspace.files() }
        let openPaths = workspace.tabs.map(\.path)
        picker = PickerModel(
            title: "Quick Open", command: .quickOpen, initialQuery: initialQuery,
            onStop: { files.cancel() }
        ) { [weak self] query in
            let matched = await PickerModel.matches(in: files) { all in
                FileFinder.match(query, in: all, openPaths: openPaths)
            }
            return matched.map { file in
                .init(title: file.name, details: file.folder, icon: "doc.text") { [weak self] in
                    await self?.jump { try await self?.workspace.open(file.path, preview: false) }
                }
            }
        }
    }

    func showSymbols(of file: OpenFile) {
        guard let server = workspace.languages.server(of: file) else { return }
        // One question for all queries.
        let symbols = Task { await server.symbols(in: file) }
        picker = PickerModel(title: "Symbols in \(file.name)", command: .symbols) { [weak self] query in
            await symbols.value.filter { query.isEmpty || $0.name.localizedCaseInsensitiveContains(query) }
                .map { symbol in
                    .init(
                        title: symbol.name, details: "\(symbol.start.line + 1)", icon: Self.icon(symbol),
                        depth: query.isEmpty ? symbol.depth : 0
                    ) { await self?.open(symbol, from: server) }
                }
        }
    }

    func showWorkspaceSymbols() {
        picker = PickerModel(title: "Symbols in Workspace", command: .workspaceSymbols) { [weak self] query in
            // The reader may be typing more.
            try? await Task.sleep(for: .milliseconds(query.isEmpty ? 0 : 60))
            guard let self, !Task.isCancelled else { return [] }
            var items: [PickerModel.Item] = []
            for server in workspace.languages.servers {
                items += await server.symbols(matching: query).map { symbol in
                    let path = self.shortPath(symbol.whole.path)
                    // Some servers name the file as what a symbol is a part of.
                    let isPart = !["", path, Paths.name(path)].contains(symbol.container)
                    return .init(title: symbol.name, details: isPart ? "\(symbol.container)  \(path)" : path, icon: Self.icon(symbol)) {
                        [weak self] in await self?.open(symbol, from: server)
                    }
                }
            }
            return items
        }
    }

    private func open(_ symbol: CodeSymbol, from server: LanguageServer) async {
        await open(
            FileLocation(path: symbol.whole.path, range: .init(start: symbol.start, end: symbol.start)), from: server)
    }

    /// By the kinds of the protocol for language servers.
    private static func icon(_ symbol: CodeSymbol) -> String {
        switch symbol.kind {
        case 1...4: "shippingbox"
        case 5, 10, 11, 23, 26: "t.square"
        case 6, 9, 12, 25: "function"
        case 7, 8, 20: "p.square"
        case 13, 14, 22: "c.square"
        default: "circle"
        }
    }
}

struct PickerView: View {
    let model: WindowModel
    @Bindable var picker: PickerModel
    @FocusState private var hasFocus: Bool

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                TextField(picker.title, text: $picker.query).textFieldStyle(.plain).font(.system(size: 15))
                    .focused($hasFocus)
                    .onKeyPress(.upArrow) { step(-1) }
                    .onKeyPress(.downArrow) { step(1) }
                    .onSubmit { model.choose(picker.selection) }
                if picker.isSearching { ProgressView().controlSize(.small) }
                Keycap(keys: picker.command.keys)
            }.padding(.horizontal, 14).frame(height: 40)
            Divider().overlay(Ink.border)
            if picker.command == .findInFiles {
                Text("Up to \(TextSearch.defaultLimit) matching lines · Disk files up to \(TextSearch.maxFileBytes / 1_048_576) MiB")
                    .font(.caption).foregroundStyle(Ink.secondary).padding(.top, 6)
            }
            if picker.items.isEmpty {
                Text(picker.isSearching ? "Searching…" : "Nothing found").foregroundStyle(Ink.secondary).padding(14)
            } else {
                list
            }
        }
        .frame(width: 560).background(Ink.surface, in: RoundedRectangle(cornerRadius: 9))
        .overlay(RoundedRectangle(cornerRadius: 9).stroke(Ink.border))
        .shadow(color: .black.opacity(0.3), radius: 18, y: 8)
        .padding(.top, 14)
        .onExitCommand { model.closePicker() }
        .onAppear { hasFocus = true }
        // Another picker replaces this one in the same view.
        .onChange(of: ObjectIdentifier(picker)) { hasFocus = true }
    }

    private func step(_ offset: Int) -> KeyPress.Result {
        picker.step(offset)
        return .handled
    }

    private var list: some View {
        ScrollViewReader { scroll in
            ScrollView {
                LazyVStack(spacing: 0) {
                    ForEach(picker.items.indices, id: \.self) { index in
                        let item = picker.items[index]
                        row(item, isSelected: index == picker.selection)
                            .contentShape(Rectangle()).onTapGesture { model.choose(item) }
                    }
                }.padding(6)
            }
            .frame(height: min(CGFloat(picker.items.count) * 26 + 12, 340))
            .onChange(of: picker.selection) { _, index in scroll.scrollTo(index) }
        }
    }

    private func row(_ item: PickerModel.Item, isSelected: Bool) -> some View {
        HStack(spacing: 8) {
            Image(systemName: item.icon).foregroundStyle(Ink.sky).frame(width: 18)
            Text(item.title).lineLimit(1)
            Spacer(minLength: 16)
            Text(item.details).foregroundStyle(Ink.secondary).lineLimit(1).truncationMode(.middle)
        }
        .padding(.leading, 8 + CGFloat(item.depth) * 16).padding(.trailing, 8).frame(height: 26)
        .background(isSelected ? Ink.sky.opacity(0.18) : .clear, in: RoundedRectangle(cornerRadius: 5))
        .accessibilityAddTraits(isSelected ? .isSelected : [])
    }
}
