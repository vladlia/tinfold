import SwiftUI
import TinCodeCore
import TinCodeKit

/// The files of all roots.
struct FilesPane: View {
    @Bindable var model: WindowModel
    @FocusState private var hasFocus: Bool
    @State private var revealTrigger = 0

    var body: some View {
        @Bindable var settings = model.settings
        VStack(spacing: 0) {
            HStack(spacing: 6) {
                sidebarTabButton(title: "Files", command: .files, active: model.sidebarTab == .files) {
                    model.sidebarTab = .files
                    model.pane = .files
                }
                sidebarTabButton(
                    title: "Git", command: .git, active: model.sidebarTab == .git,
                    badge: model.workspace.git.totalChangeCount
                ) {
                    model.sidebarTab = .git
                    model.pane = .files
                }
                Spacer(minLength: 4)
                if model.sidebarTab == .files {
                    Button { model.perform(.quickOpen) } label: {
                        Image(systemName: "magnifyingglass")
                    }.buttonStyle(.borderless).help(AppCommand.quickOpen.hint)
                    Button { model.perform(.newFile) } label: {
                        Image(systemName: "doc.badge.plus")
                    }.buttonStyle(.borderless).help(AppCommand.newFile.hint)
                    Menu {
                        Toggle("Always Select Opened File", isOn: $settings.alwaysSelectOpenedFile)
                        Toggle("Open File on Tree Selection", isOn: $settings.openOnTreeSelect)
                        Divider()
                        Button("Reveal Active File") { revealTrigger += 1 }
                            .disabled(model.workspace.selected.flatMap { model.workspace.tree(of: $0.path) } == nil)
                    } label: {
                        Image(systemName: "ellipsis")
                    }
                    .menuStyle(.borderlessButton)
                    .menuIndicator(.hidden)
                    .fixedSize()
                    .help("File Panel Options")
                } else {
                    Button {
                        Task { await model.workspace.git.refreshAll() }
                    } label: {
                        Image(systemName: "arrow.clockwise")
                    }.buttonStyle(.borderless).help("Refresh Git Status")
                }
            }.padding(.horizontal, 10).frame(height: 36)
            Divider().overlay(Ink.border)
            if model.sidebarTab == .files {
                tree
            } else {
                GitPane(model: model)
            }
        }.background(Ink.surface)
    }

    private func sidebarTabButton(
        title: String, command: AppCommand, active: Bool, badge: Int = 0, action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Text(title)
                    .font(.system(size: 12, weight: active ? .semibold : .medium))
                    .foregroundStyle(active ? Ink.text : Ink.secondary)
                if badge > 0 {
                    Text("\(badge)")
                        .font(.system(size: 10, weight: .semibold, design: .monospaced))
                        .padding(.horizontal, 5)
                        .padding(.vertical, 1)
                        .background(Ink.sky.opacity(0.2), in: Capsule())
                        .foregroundStyle(Ink.sky)
                }
                Keycap(keys: command.keys)
            }
            .padding(.horizontal, 7)
            .frame(height: 24)
            .background(active ? Ink.control : .clear, in: RoundedRectangle(cornerRadius: 5))
            .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(active ? Ink.border : .clear, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .help(command.hint)
    }

    private var tree: some View {
        ScrollViewReader { scroll in
            List(selection: $model.treeSelection) {
                ForEach(model.workspace.trees) { tree in
                    ForEach(tree.rows) { row in
                        TreeRow(model: model, tree: tree, row: row).id(row.path)
                        if model.naming == .create(in: row.path, isFolder: true)
                            || model.naming == .create(in: row.path, isFolder: false)
                        {
                            NameField(model: model, name: "").padding(.leading, CGFloat(row.depth + 1) * 14 + 34)
                        }
                    }
                }.listRowSeparator(.hidden)
            }
            .listStyle(.sidebar).scrollContentBackground(.hidden)
            .contextMenu(forSelectionType: String.self) { paths in
                ForEach([AppCommand.newFile, .newFolder, .rename, .trash, .reveal], id: \.self) { command in
                    Button("\(command.label)  \(command.keys)") {
                        if let path = paths.first { model.treeSelection = path }
                        model.pane = .files
                        model.perform(command)
                    }
                }
            } primaryAction: { paths in
                if let path = paths.first { activate(path) }
            }
            .focused($hasFocus)
            .onChange(of: model.treeSelection) { _, path in if let path { model.showPreview(path) } }
            .onChange(of: model.workspace.selected?.path, initial: true) { _, _ in
                if model.settings.alwaysSelectOpenedFile { revealAndScroll(using: scroll) }
            }
            .onChange(of: model.settings.alwaysSelectOpenedFile) { _, enabled in
                if enabled { revealAndScroll(using: scroll) }
            }
            .onChange(of: revealTrigger) { _, _ in revealAndScroll(using: scroll) }
            .onChange(of: hasFocus) { _, focused in if focused { model.pane = .files } }
            .onChange(of: model.showingPalette) { _, showing in
                if !showing && model.pane == .files { hasFocus = true }
            }
            .onChange(of: model.pane, initial: true) { _, pane in if pane == .files { hasFocus = true } }
            .onKeyPress(.return) { run(.rename) }
            .onKeyPress(.delete, phases: .down) { $0.modifiers == .command ? run(.trash) : .ignored }
            .onKeyPress(.rightArrow) { expand(true) }
            .onKeyPress(.leftArrow) { expand(false) }
        }
    }

    private func revealAndScroll(using scroll: ScrollViewProxy) {
        guard let path = model.revealActiveFileInTree() else { return }
        Task { @MainActor in
            await Task.yield()
            scroll.scrollTo(path)
        }
    }

    private func run(_ command: AppCommand) -> KeyPress.Result {
        guard model.naming == nil, model.action(for: command) != nil else { return .ignored }
        model.perform(command)
        return .handled
    }

    /// The left arrow on a file or a closed folder goes to the folder around it.
    private func expand(_ isExpanded: Bool) -> KeyPress.Result {
        guard model.naming == nil, let path = model.treeSelection, let row = model.workspace.row(path),
            let tree = model.workspace.tree(of: path)
        else { return .ignored }
        if row.isFolder, row.isExpanded != isExpanded {
            tree.setExpanded(path, isExpanded)
        } else if !isExpanded, path != tree.root {
            model.treeSelection = Paths.parent(path)
        }
        return .handled
    }

    private func activate(_ path: String) {
        guard let row = model.workspace.row(path) else { return }
        if row.isFolder {
            model.workspace.tree(of: path)?.setExpanded(path, !row.isExpanded)
        } else {
            model.pane = .editor
            Task {
                await model.open(path, preview: false)
                model.editor.focus()
            }
        }
    }
}

private struct TreeRow: View {
    let model: WindowModel
    let tree: FileTree
    let row: FileTree.Row
    @State private var lastTap = Date.distantPast

    var body: some View {
        let status = row.isFolder ? nil : model.workspace.git.status(forCanonicalPath: row.path)
        let dirtyFolder = row.isFolder && model.workspace.git.hasDirtyChildren(folderPath: row.path)
        let rootRepo = row.isFolder ? model.workspace.git.repoAtRoot(row.path) : nil
        HStack(spacing: 5) {
            Image(systemName: "chevron.right").font(.caption2.bold())
                .rotationEffect(.degrees(row.isExpanded ? 90 : 0)).frame(width: 12, height: 16)
                .opacity(row.isFolder ? 1 : 0)
            Image(systemName: icon).foregroundStyle(row.isFolder ? Ink.sky : Ink.secondary).frame(width: 16)
            if model.naming == .rename(row.path) {
                NameField(model: model, name: row.name)
            } else {
                Text(row.name).lineLimit(1).truncationMode(.middle)
                    .fontWeight(row.depth == 0 ? .semibold : .regular)
                    .foregroundStyle(status.map(Self.statusColor) ?? Ink.text)
            }
            if row.depth == 0, tree.isMissing { Text("Not found").font(.caption).foregroundStyle(Ink.coral) }
            Spacer(minLength: 4)
            if let rootRepo, rootRepo.isTrusted {
                Text(rootRepo.head.displayName)
                    .font(.system(size: 10, design: .monospaced))
                    .foregroundStyle(Ink.secondary)
                    .padding(.horizontal, 5)
                    .padding(.vertical, 1)
                    .background(Ink.control, in: Capsule())
                    .lineLimit(1)
            }
            if let badge = status?.badge {
                Text(badge.rawValue)
                    .font(.system(size: 10.5, weight: .bold, design: .monospaced))
                    .foregroundStyle(status.map(Self.statusColor) ?? Ink.secondary)
            } else if dirtyFolder {
                Circle()
                    .fill(Ink.amber)
                    .frame(width: 5, height: 5)
            }
        }
        .padding(.leading, CGFloat(row.depth) * 14)
        .opacity(row.isIgnored ? 0.5 : 1)
        .frame(maxWidth: .infinity, minHeight: 22, alignment: .leading)
        .contentShape(Rectangle())
        .onTapGesture { handleClick() }
        .help(row.path)
    }

    private static func statusColor(_ status: GitFileStatus) -> Color {
        switch status.badge {
        case .added, .untracked: Ink.mint
        case .deleted, .conflicted: Ink.coral
        case .renamed, .copied, .typeChanged: Ink.sky
        default: Ink.amber
        }
    }

    private func handleClick() {
        guard model.naming == nil else { return }
        let now = Date()
        let isDoubleClick = now.timeIntervalSince(lastTap) < 0.35
        lastTap = now
        let wasSelected = model.treeSelection == row.path
        model.pane = .files
        model.treeSelection = row.path
        if row.isFolder {
            tree.setExpanded(row.path, !row.isExpanded)
        } else if isDoubleClick {
            model.pane = .editor
            Task {
                await model.open(row.path, preview: false)
                model.editor.focus()
            }
        } else if wasSelected {
            model.showPreview(row.path)
        }
    }

    private var icon: String {
        if row.depth == 0, tree.isMissing { return "questionmark.folder" }
        return row.isFolder ? (row.isExpanded ? "folder.fill" : "folder") : "doc.text"
    }
}

/// Return accepts the name, and Escape or a click elsewhere drops it.
private struct NameField: View {
    let model: WindowModel
    @State var name: String
    @FocusState private var hasFocus: Bool

    var body: some View {
        TextField("Name", text: $name)
            .textFieldStyle(.roundedBorder).focused($hasFocus)
            .onAppear { hasFocus = true }
            .onSubmit { model.finishNaming(name) }
            .onExitCommand { model.naming = nil }
            .onChange(of: hasFocus) { _, focused in if !focused { model.naming = nil } }
    }
}
