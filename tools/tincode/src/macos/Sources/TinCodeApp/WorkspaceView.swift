import SwiftUI
import TinCodeCore
import TinCodeKit

struct WorkspaceView: View {
    @Bindable var model: WindowModel

    var body: some View {
        VStack(spacing: 0) {
            TopBar(model: model)
            panes
            StatusBar(model: model)
        }
        .foregroundStyle(Ink.text).tint(Ink.sky).background(Ink.canvas)
        .overlay {
            if model.showingPalette {
                CommandPalette(
                    AppCommand.palette, icon: { $0.paletteIcon },
                    enabled: { $0.isForApp || model.action(for: $0) != nil },
                    dismiss: model.dismissPalette, run: model.runFromPalette)
            } else if let picker = model.picker {
                ZStack(alignment: .top) {
                    DismissalBackdrop(opacity: 0.18) { model.closePicker() }
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                    PickerView(model: model, picker: picker)
                        .padding(.top, 36)
                }
            }
        }
        .zoomed(by: model.settings.zoom)
        .sheet(item: $model.sheet) { sheet in
            Group {
                switch sheet {
                case .peek(let browser): SourceView(browser: browser)
                case .edit(let review): EditSheet(model: model, review: review).modifier(SheetViewport(scale: model.settings.zoom))
                case .shortcuts:
                    TinCodeShortcuts.makeView(showingVim: model.settings.vim)
                        .foregroundStyle(Ink.text).background(Ink.canvas)
                case .runConfig:
                    RunConfigSheet(model: model).foregroundStyle(Ink.text)
                        .modifier(SheetViewport(scale: model.settings.zoom))
                case .settings:
                    SettingsSheet(model: model).foregroundStyle(Ink.text)
                        .modifier(SheetViewport(scale: model.settings.zoom))
                }
            }
            .zoomed(by: model.settings.zoom)
        }
        .environment(\.showsHotKeys, model.settings.showHotKeys)
    }

    private static let sidebarRange: ClosedRange<CGFloat> = 180...480
    private static let defaultSidebarWidth: CGFloat = 250

    private var idealSidebarWidth: CGFloat {
        guard let saved = model.workspace.sidebarWidth else { return Self.defaultSidebarWidth }
        return min(max(CGFloat(saved), Self.sidebarRange.lowerBound), Self.sidebarRange.upperBound)
    }

    private var panes: some View {
        HSplitView {
            if !model.workspace.trees.isEmpty {
                FilesPane(model: model)
                    .frame(
                        minWidth: Self.sidebarRange.lowerBound,
                        idealWidth: idealSidebarWidth,
                        maxWidth: Self.sidebarRange.upperBound)
                    .background(SidebarDividerRestorer(width: model.workspace.sidebarWidth, range: Self.sidebarRange))
                    .onGeometryChange(for: CGFloat.self) { $0.size.width } action: { oldWidth, width in
                        guard oldWidth > 0, oldWidth != width, Self.sidebarRange.contains(width) else { return }
                        model.workspace.setSidebarWidth(Double(width))
                    }
            }
            VStack(spacing: 0) {
                if !model.workspace.allTabs.isEmpty {
                    TabBar(model: model)
                    Divider().overlay(Ink.border)
                }
                if let problem = model.problem {
                    Banner(text: problem) { Button("Dismiss") { model.problem = nil } }
                }
                if let file = model.workspace.selected, model.workspace.selectedSnapshot == nil {
                    FileBanner(file: file, model: model)
                }
                GitDiffBanner(model: model)
                VSplitView {
                    editorArea
                        .frame(minHeight: 120, maxHeight: .infinity).layoutPriority(1)
                    switch model.drawer {
                    case .problems: ProblemsPane(model: model).frame(minHeight: 150, maxHeight: 500)
                    case .uses:
                        if let search = model.uses {
                            UsesPane(model: model, search: search).id(ObjectIdentifier(search))
                                .frame(minHeight: 150, maxHeight: 500)
                        }
                    case .output: OutputPane(model: model).frame(minHeight: 150, maxHeight: 500)
                    case nil: EmptyView()
                    }
                }
            }.frame(minWidth: 360, maxWidth: .infinity, maxHeight: .infinity).layoutPriority(1)
        }
        .onChange(of: model.workspace.selected?.id, initial: true) { _, _ in
            model.scheduleGitHunkUpdate(immediate: true)
        }
        .onChange(of: model.workspace.selectedSnapshot?.id) { _, _ in
            model.scheduleGitHunkUpdate(immediate: true)
        }
        .onChange(of: model.workspace.git.repos.map(\.indexRevision.generation)) { _, _ in
            model.scheduleGitHunkUpdate(immediate: true)
        }
    }

    @ViewBuilder
    private var editorArea: some View {
        if let snapshot = model.workspace.selectedSnapshot, snapshot.isBinaryOrTooLarge {
            VStack(spacing: 10) {
                Image(systemName: "doc.questionmark")
                    .font(.system(size: 28))
                    .foregroundStyle(Ink.secondary)
                Text(snapshot.title).font(.headline)
                Text(snapshot.placeholderMessage ?? "Binary or oversized file cannot be diffed.")
                    .font(.caption)
                    .foregroundStyle(Ink.secondary)
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(InkCanvas())
        } else {
            CodeEditor(host: model)
                .overlay {
                    if model.workspace.selected == nil && model.workspace.selectedSnapshot == nil {
                        Welcome(model: model)
                    }
                }
        }
    }
}

private struct SidebarDividerRestorer: NSViewRepresentable {
    let width: Double?
    let range: ClosedRange<CGFloat>

    final class Coordinator {
        var applied = false
    }

    func makeCoordinator() -> Coordinator { Coordinator() }
    func makeNSView(context: Context) -> NSView { NSView() }

    func updateNSView(_ view: NSView, context: Context) {
        guard !context.coordinator.applied, let width else { return }
        let clamped = min(max(CGFloat(width), range.lowerBound), range.upperBound)
        DispatchQueue.main.async {
            guard !context.coordinator.applied else { return }
            var current: NSView? = view.superview
            while let candidate = current {
                if let split = candidate as? NSSplitView, split.isVertical, split.arrangedSubviews.count > 1 {
                    context.coordinator.applied = true
                    split.setPosition(clamped, ofDividerAt: 0)
                    return
                }
                current = candidate.superview
            }
        }
    }
}

private struct Welcome: View {
    let model: WindowModel

    var body: some View {
        VStack(spacing: 14) {
            Text("TinCode").font(Ink.heading(30))
            if model.workspace.trees.isEmpty {
                Button {
                    NSApp.sendAction(#selector(AppDelegate.chooseFolder), to: nil, from: nil)
                } label: {
                    HStack {
                        Text("Open Folder")
                        Keycap(keys: AppCommand.openFolder.keys)
                    }
                }.controlSize(.large)
            } else {
                Button {
                    model.perform(.quickOpen)
                } label: {
                    HStack {
                        Text("Quick Open")
                        Keycap(keys: AppCommand.quickOpen.keys)
                    }
                }.controlSize(.large)
            }
        }.frame(maxWidth: .infinity, maxHeight: .infinity).background(InkCanvas())
    }
}

private struct TabBar: View {
    let model: WindowModel

    var body: some View {
        ScrollViewReader { scroll in
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 0) {
                    ForEach(model.workspace.allTabs) { tab in
                        switch tab {
                        case .file(let file):
                            FileTab(model: model, file: file).id(tab.id)
                        case .snapshot(let snapshot):
                            SnapshotTab(model: model, snapshot: snapshot).id(tab.id)
                        }
                    }
                }
            }
            .frame(height: 36).background(Ink.surface)
            .onChange(of: model.workspace.selectedSnapshot?.id ?? model.workspace.selected?.id, initial: true) { _, id in
                scroll.scrollTo(id)
            }
        }
    }
}

private struct SnapshotTab: View {
    let model: WindowModel
    let snapshot: GitSnapshot

    private var isSelected: Bool { model.workspace.selectedSnapshot?.id == snapshot.id }

    var body: some View {
        HStack(spacing: 6) {
            Image(systemName: "arrow.triangle.branch")
                .font(.caption2)
                .foregroundStyle(Ink.sky)
            Text(snapshot.title)
                .lineLimit(1)
                .foregroundStyle(isSelected ? Ink.text : Ink.secondary)
            Button {
                model.closeSnapshot(snapshot)
            } label: {
                Image(systemName: "xmark").font(.caption2.bold()).frame(width: 14, height: 14)
            }.buttonStyle(.plain).foregroundStyle(Ink.secondary).accessibilityLabel("Close \(snapshot.title)")
            if isSelected { Keycap(keys: AppCommand.closeTab.keys) }
        }
        .padding(.horizontal, 12).frame(height: 36)
        .background(isSelected ? Ink.canvas : .clear)
        .overlay(alignment: .top) { if isSelected { Ink.sky.frame(height: 2) } }
        .overlay(alignment: .trailing) { Ink.border.frame(width: 1) }
        .contentShape(Rectangle())
        .onTapGesture {
            model.pane = .editor
            model.workspace.selectSnapshot(snapshot)
        }
        .help(snapshot.title)
    }
}

private struct GitDiffBanner: View {
    let model: WindowModel

    var body: some View {
        if let snapshot = model.workspace.selectedSnapshot {
            switch snapshot.kind {
            case .staged(let repoID, let repoPath, let origPath, _, _):
                Banner(text: "Staged Diff — \(repoPath) (Read-Only)", color: Ink.mint) {
                    if let repo = model.workspace.git.repos.first(where: { $0.id == repoID }) {
                        Button("Unstage File") {
                            let file = GitChangedFile(
                                repositoryID: repoID, repoPath: repoPath, originalRepoPath: origPath,
                                section: .staged, kind: origPath != nil ? .renamed : .modified)
                            Task {
                                await model.attempt { try await model.workspace.git.unstageFile(in: repo, file: file) }
                                model.closeSnapshot(snapshot)
                            }
                        }
                        Button("Open File") {
                            let fullPath = Paths.join(repo.root, repoPath)
                            Task { await model.open(fullPath, preview: false) }
                        }
                    }
                    Button("Close") { model.closeSnapshot(snapshot) }
                }
            case .deletedWorking(let repoID, let repoPath, _):
                Banner(text: "Deleted in Working Tree — \(repoPath) (Read-Only)", color: Ink.coral) {
                    if let repo = model.workspace.git.repos.first(where: { $0.id == repoID }) {
                        let file = GitChangedFile(
                            repositoryID: repoID, repoPath: repoPath, originalRepoPath: nil,
                            section: .unstaged, kind: .deleted)
                        Button("Stage Deletion") {
                            Task {
                                await model.attempt { try await model.workspace.git.stageFile(in: repo, file: file) }
                                model.closeSnapshot(snapshot)
                            }
                        }
                        Button("Restore") {
                            Task {
                                await model.attempt { try await model.workspace.git.discardFile(in: repo, file: file) }
                                model.closeSnapshot(snapshot)
                            }
                        }
                    }
                    Button("Close") { model.closeSnapshot(snapshot) }
                }
            case .commit(_, _, let shortHash, let subject, let repoPath, _):
                Banner(text: "Commit \(shortHash): \(subject) — \(repoPath) (Read-Only)", color: Ink.sky) {
                    Button("Close") { model.closeSnapshot(snapshot) }
                }
            }
        } else if let file = model.workspace.selected, model.workingDiffFiles.contains(file.id) {
            Banner(text: "Working Diff — \(file.name) (Index → Working Tree)", color: Ink.sky) {
                if let repo = model.workspace.git.repo(owning: file.path),
                    let repoPath = model.workspace.git.repoPath(of: file.path, in: repo)
                {
                    Button("Stage File") {
                        let changed = GitChangedFile(
                            repositoryID: repo.id, repoPath: repoPath, originalRepoPath: nil,
                            section: .unstaged, kind: .modified)
                        Task {
                            await model.attempt { try await model.workspace.git.stageFile(in: repo, file: changed) }
                            model.scheduleGitHunkUpdate(immediate: true)
                        }
                    }
                }
                Button("Edit File") { model.exitWorkingDiff(for: file) }
            }
        }
    }
}

private struct FileTab: View {
    let model: WindowModel
    let file: OpenFile

    private var isSelected: Bool { model.workspace.selectedSnapshot == nil && model.workspace.selected === file }

    var body: some View {
        HStack(spacing: 7) {
            if file.isEdited { Circle().fill(Ink.amber).frame(width: 7, height: 7).accessibilityLabel("Unsaved") }
            Text(file.name).italic(model.workspace.preview === file)
                .strikethrough(file.status == .missing).lineLimit(1)
                .foregroundStyle(file.status == .normal ? isSelected ? Ink.text : Ink.secondary : Ink.coral)
            Button {
                Task { await model.close(file) }
            } label: {
                Image(systemName: "xmark").font(.caption2.bold()).frame(width: 14, height: 14)
            }.buttonStyle(.plain).foregroundStyle(Ink.secondary).accessibilityLabel("Close \(file.name)")
            if isSelected { Keycap(keys: AppCommand.closeTab.keys) }
        }
        .padding(.horizontal, 12).frame(height: 36)
        .background(isSelected ? Ink.canvas : .clear)
        .overlay(alignment: .top) { if isSelected { Ink.sky.frame(height: 2) } }
        .overlay(alignment: .trailing) { Ink.border.frame(width: 1) }
        .contentShape(Rectangle())
        .onTapGesture(count: 2) { model.workspace.keep(file) }
        .simultaneousGesture(
            TapGesture().onEnded {
                model.pane = .editor
                model.workspace.select(file)
            }
        )
        .help(file.path)
    }
}

/// Says why a file isn't saved, and offers what to do.
private struct FileBanner: View {
    let file: OpenFile
    let model: WindowModel

    var body: some View {
        if file.readOnly != nil {
            if file.status != .normal { Banner(text: "\(file.name) has changed on disk. This is its old text.") {} }
        } else if file.status == .conflict {
            Banner(text: "Another program changed \(file.name), and you have edits here.") {
                Button("Reload") { Task { await file.reload() } }
                Button("Keep Mine") {
                    Task {
                        await model.editor.flush()
                        try? file.keepMine()
                    }
                }
            }
        } else if file.status == .missing {
            Banner(text: "\(file.name) was deleted or moved. The text is only here.") {
                Button {
                    model.perform(.save)
                } label: {
                    HStack {
                        Text("Save Again")
                        Keycap(keys: AppCommand.save.keys)
                    }
                }
            }
        }
        if let failure = file.failure { Banner(text: failure) {} }
        if let reason = file.readOnly { Banner(text: reason + " It is read-only.", color: Ink.sky) {} }
    }
}

private struct Banner<Actions: View>: View {
    let text: String
    var color = Ink.amber
    @ViewBuilder let actions: Actions

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(color)
            Text(text).lineLimit(3).textSelection(.enabled)
            Spacer()
            actions
        }
        .padding(.horizontal, 14).padding(.vertical, 8)
        .background(color.opacity(0.14))
        .overlay(alignment: .bottom) { color.opacity(0.4).frame(height: 1) }
    }
}

// Keep forms at their natural size until zoom would push their actions off screen.
private struct SheetViewport: ViewModifier {
    let scale: CGFloat
    @State private var size: CGSize?

    func body(content: Content) -> some View {
        let screen = (NSApp.mainWindow?.screen ?? .main)?.visibleFrame.size ?? CGSize(width: 1200, height: 800)
        ScrollView([.horizontal, .vertical]) {
            content.fixedSize().onGeometryChange(for: CGSize.self) { $0.size } action: { size = $0 }
        }
        .scrollBounceBehavior(.basedOnSize)
        .frame(
            width: min(size?.width ?? 400, screen.width * 0.9 / scale),
            height: min(size?.height ?? 300, screen.height * 0.82 / scale))
    }
}
