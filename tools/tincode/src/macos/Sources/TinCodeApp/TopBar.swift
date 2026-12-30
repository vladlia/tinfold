import AppKit
import SwiftUI
import TinCodeCore
import TinCodeKit

/// Ultra-minimalist top bar: brand, history, component switcher, file pill on the left;
/// Run, Vim pill, keystrokes toggle, and Shortcuts button on the right.
struct TopBar: View {
    @Bindable var model: WindowModel

    var body: some View {
        HStack(spacing: 8) {
            brand
            historyButtons
            if !model.workspace.components.isEmpty {
                componentSwitcher
            }
            if !model.workspace.git.repos.isEmpty {
                branchSwitcher
            }
            if !model.workspace.trees.isEmpty {
                filePill
            }
            Spacer(minLength: 12)
            runButton
            vimPill
            keystrokesButton
            shortcutsButton
        }
        .padding(.horizontal, 12)
        .frame(height: 38)
        .background(Ink.surface)
        .overlay(alignment: .bottom) { Ink.border.frame(height: 1) }
    }

    private var brand: some View {
        HStack(spacing: 7) {
            if let icon = AppDelegate.appIcon {
                Image(nsImage: icon)
                    .resizable()
                    .interpolation(.high)
                    .frame(width: 20, height: 20)
                    .clipShape(RoundedRectangle(cornerRadius: 4))
                    .accessibilityHidden(true)
            }
            Text("TinCode").font(Ink.heading(14)).fixedSize()
        }
    }

    private var historyButtons: some View {
        HStack(spacing: 4) {
            barButton(systemName: "arrow.left", command: .back, disabled: !model.workspace.canGoBack) {
                model.perform(.back)
            }
            barButton(systemName: "arrow.right", command: .forward, disabled: !model.workspace.canGoForward) {
                model.perform(.forward)
            }
        }
    }

    private var componentSwitcher: some View {
        Menu {
            Button {
                model.workspace.selectComponent(nil)
            } label: {
                if model.workspace.activeComponent == nil {
                    Label("All Workspace", systemImage: "checkmark")
                } else {
                    Text("All Workspace")
                }
            }
            Divider()
            ForEach(model.workspace.components) { component in
                Button {
                    model.workspace.selectComponent(component)
                    model.treeSelection = component.path
                } label: {
                    let title = "\(component.relativePath)  (\(component.ecosystem.displayName))"
                    if model.workspace.activeComponent == component {
                        Label(title, systemImage: "checkmark")
                    } else {
                        Text(title)
                    }
                }
            }
        } label: {
            HStack(spacing: 5) {
                Image(systemName: "shippingbox").font(.system(size: 11)).foregroundStyle(Ink.sky)
                Text(model.workspace.activeComponent?.name ?? "Workspace")
                    .font(.system(size: 12, weight: .medium)).lineLimit(1)
                Image(systemName: "chevron.down").font(.system(size: 9, weight: .semibold)).foregroundStyle(Ink.secondary)
            }
            .padding(.horizontal, 9)
            .frame(height: 26)
            .background(Ink.control, in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Ink.border, lineWidth: 1))
        }
        .menuStyle(.borderlessButton)
        .fixedSize()
        .help("Switch active workspace component")
    }

    private var branchSwitcher: some View {
        let active = model.workspace.git.activeRepo
        let multiRepo = model.workspace.git.repos.count > 1
        return Button {
            model.showingBranchSwitcher.toggle()
        } label: {
            HStack(spacing: 5) {
                Image(systemName: "arrow.triangle.branch")
                    .font(.system(size: 11, weight: .medium))
                    .foregroundStyle((active?.operationState ?? .none) != .none ? Ink.amber : Ink.mint)
                if let active {
                    if multiRepo {
                        Text(active.name)
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(Ink.secondary)
                            .lineLimit(1)
                    }
                    Text(active.isTrusted ? active.head.displayName : "Untrusted")
                        .font(.system(size: 12, weight: .medium, design: .monospaced))
                        .lineLimit(1)
                        .truncationMode(.middle)
                    if active.operationState != .none {
                        Text(active.operationState.label)
                            .font(.system(size: 10, weight: .semibold))
                            .foregroundStyle(Ink.amber)
                    }
                }
                Keycap(keys: AppCommand.switchBranch.keys)
            }
            .padding(.horizontal, 9)
            .frame(height: 26)
            .background(Ink.control, in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Ink.border, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .help(AppCommand.switchBranch.hint)
        .popover(isPresented: $model.showingBranchSwitcher, arrowEdge: .bottom) {
            BranchSwitcherPopover(model: model)
        }
    }

    private var filePill: some View {
        Button { model.perform(.quickOpen) } label: {
            HStack(spacing: 8) {
                Text(model.workspace.selected.map { model.shortPath($0.path) } ?? "Find File…")
                    .font(.system(size: 12, design: .monospaced))
                    .foregroundStyle(model.workspace.selected == nil ? Ink.secondary : Ink.text)
                    .lineLimit(1)
                    .truncationMode(.middle)
                Keycap(keys: AppCommand.quickOpen.keys)
            }
            .padding(.horizontal, 10)
            .frame(height: 26)
            .background(Ink.control, in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Ink.border, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .help(AppCommand.quickOpen.hint)
    }

    private var runButton: some View {
        let running = model.workspace.runner.isRunning
        let disabled = model.workspace.trees.isEmpty
        return Button { model.perform(.run) } label: {
            ViewThatFits(in: .horizontal) {
                runLabel(running: running, showText: true, showKeys: true)
                runLabel(running: running, showText: false, showKeys: true)
                runLabel(running: running, showText: false, showKeys: false)
            }
            .padding(.horizontal, 9)
            .frame(height: 26)
            .background(
                (running ? Ink.coral : Ink.mint).opacity(disabled ? 0.06 : 0.14),
                in: RoundedRectangle(cornerRadius: 6))
            .overlay(
                RoundedRectangle(cornerRadius: 6).strokeBorder(
                    (running ? Ink.coral : Ink.mint).opacity(disabled ? 0.25 : 0.55), lineWidth: 1))
        }
        .buttonStyle(.plain)
        .disabled(disabled)
        .opacity(disabled ? 0.5 : 1)
        .help(running ? "Stop  \(AppCommand.run.keys)" : AppCommand.run.hint)
    }

    private func runLabel(running: Bool, showText: Bool, showKeys: Bool) -> some View {
        HStack(spacing: 5) {
            Image(systemName: running ? "stop.fill" : "play.fill")
                .font(.system(size: 10.5, weight: .semibold))
                .foregroundStyle(running ? Ink.coral : Ink.mint)
            if showText {
                Text(running ? "Stop" : "Run").font(.system(size: 12, weight: .medium)).fixedSize()
            }
            if showKeys {
                Keycap(keys: AppCommand.run.keys)
            }
        }
    }

    private var vimPill: some View {
        Button { model.settings.vim.toggle() } label: {
            HStack(spacing: 5) {
                Circle()
                    .fill(model.settings.vim ? Ink.sky : Ink.secondary.opacity(0.45))
                    .frame(width: 6, height: 6)
                Text("VIM").font(.system(size: 11, weight: .semibold, design: .monospaced)).fixedSize()
                Keycap(keys: AppCommand.vim.keys)
            }
            .foregroundStyle(model.settings.vim ? Ink.sky : Ink.secondary)
            .padding(.horizontal, 9)
            .frame(height: 26)
            .background(model.settings.vim ? Ink.sky.opacity(0.16) : Ink.control, in: Capsule())
            .overlay(Capsule().strokeBorder(model.settings.vim ? Ink.sky.opacity(0.7) : Ink.border, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .help(AppCommand.vim.hint)
    }

    private var keystrokesButton: some View {
        Button {
            NSApp.sendAction(#selector(AppDelegate.performAppCommand), to: nil, from: keystrokesMenuItem)
        } label: {
            HStack(spacing: 5) {
                Image(systemName: "keyboard")
                    .font(.system(size: 12))
                    .foregroundStyle(model.settings.showKeystrokes ? Ink.sky : Ink.secondary)
                Keycap(keys: AppCommand.keystrokes.keys)
            }
            .padding(.horizontal, 8)
            .frame(height: 26)
            .background(model.settings.showKeystrokes ? Ink.sky.opacity(0.14) : Ink.control, in: RoundedRectangle(cornerRadius: 6))
            .overlay(
                RoundedRectangle(cornerRadius: 6).strokeBorder(
                    model.settings.showKeystrokes ? Ink.sky.opacity(0.6) : Ink.border, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .help(AppCommand.keystrokes.hint)
    }

    private var keystrokesMenuItem: NSMenuItem {
        let item = NSMenuItem()
        item.representedObject = AppCommand.keystrokes.rawValue
        return item
    }

    private var shortcutsButton: some View {
        Button { model.perform(.shortcutGuide) } label: {
            ViewThatFits(in: .horizontal) {
                HStack(spacing: 6) {
                    Text("Shortcuts").font(.system(size: 12, weight: .medium)).fixedSize()
                    Keycap(keys: AppCommand.shortcutGuide.keys)
                }
                HStack(spacing: 5) {
                    Image(systemName: "command").font(.system(size: 11.5))
                    Keycap(keys: AppCommand.shortcutGuide.keys)
                }
            }
            .padding(.horizontal, 9)
            .frame(height: 26)
            .background(Ink.control, in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Ink.border, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .help("\(AppCommand.shortcutGuide.hint) · ⌃⌃ quick HUD")
    }

    private func barButton(
        systemName: String, command: AppCommand, disabled: Bool, action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: systemName).font(.system(size: 11, weight: .medium))
                Keycap(keys: command.keys)
            }
            .foregroundStyle(disabled ? Ink.secondary.opacity(0.45) : Ink.text)
            .padding(.horizontal, 7)
            .frame(height: 26)
            .background(Ink.control, in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Ink.border, lineWidth: 1))
        }
        .buttonStyle(.plain)
        .disabled(disabled)
        .help(command.hint)
    }
}

private struct BranchSwitcherPopover: View {
    @Bindable var model: WindowModel
    @State private var query = ""
    @State private var newBranchName = ""
    @State private var creatingBranch = false
    @State private var selectedRepoID: String?
    @State private var busy = false

    private var repo: GitRepo? {
        if let id = selectedRepoID, let found = model.workspace.git.repos.first(where: { $0.id == id }) {
            return found
        }
        return model.workspace.git.activeRepo
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            if model.workspace.git.repos.count > 1 {
                Picker("Repository", selection: Binding(
                    get: { repo?.id ?? "" },
                    set: { id in
                        selectedRepoID = id
                        model.workspace.git.activeRepoID = id
                        if let r = model.workspace.git.repos.first(where: { $0.id == id }), r.isTrusted {
                            Task { try? await model.workspace.git.loadBranches(for: r) }
                        }
                    }
                )) {
                    ForEach(model.workspace.git.repos) { r in
                        Text(r.displayLabel).tag(r.id)
                    }
                }
                .labelsHidden()
            }

            if let repo {
                if !repo.isTrusted {
                    VStack(alignment: .leading, spacing: 6) {
                        Text("Trust this repository to view and switch branches.")
                            .font(.caption)
                            .foregroundStyle(Ink.secondary)
                        Button("Trust Repository…") {
                            Task {
                                await model.workspace.git.trustRepository(repo)
                                if repo.isTrusted { _ = try? await model.workspace.git.loadBranches(for: repo) }
                            }
                        }
                    }
                    .padding(.vertical, 4)
                } else {
                    TextField("Filter branches…", text: $query)
                        .textFieldStyle(.roundedBorder)

                    if creatingBranch {
                        HStack(spacing: 6) {
                            TextField("New branch name", text: $newBranchName)
                                .textFieldStyle(.roundedBorder)
                                .onSubmit { createBranch(in: repo) }
                            Button("Create") { createBranch(in: repo) }
                                .disabled(busy || newBranchName.trimmingCharacters(in: .whitespaces).isEmpty)
                            Button("Cancel") {
                                creatingBranch = false
                                newBranchName = ""
                            }
                        }
                    } else {
                        Button {
                            creatingBranch = true
                        } label: {
                            Label("New Branch…", systemImage: "plus.circle")
                                .font(.system(size: 12, weight: .medium))
                        }
                        .buttonStyle(.plain)
                        .foregroundStyle(Ink.sky)
                    }

                    Divider().overlay(Ink.border)

                    ScrollView {
                        LazyVStack(alignment: .leading, spacing: 2) {
                            let filtered = filteredBranches(in: repo)
                            let locals = filtered.filter { !$0.isRemote }
                            let remotes = filtered.filter { $0.isRemote }

                            if !locals.isEmpty {
                                Text("Local").font(.caption2.bold()).foregroundStyle(Ink.secondary).padding(.top, 2)
                                ForEach(locals) { branch in
                                    branchRow(branch, in: repo)
                                }
                            }
                            if !remotes.isEmpty {
                                Text("Remote").font(.caption2.bold()).foregroundStyle(Ink.secondary).padding(.top, 6)
                                ForEach(remotes) { branch in
                                    branchRow(branch, in: repo)
                                }
                            }
                            if locals.isEmpty && remotes.isEmpty {
                                Text("No matching branches")
                                    .font(.caption)
                                    .foregroundStyle(Ink.secondary)
                                    .padding(.vertical, 8)
                            }
                        }
                    }
                    .frame(maxHeight: 260)
                }
            }
        }
        .padding(12)
        .frame(width: 300)
        .background(Ink.surface)
        .onAppear {
            selectedRepoID = model.workspace.git.activeRepo?.id
            if let repo, repo.isTrusted {
                Task { try? await model.workspace.git.loadBranches(for: repo) }
            }
        }
    }

    private func filteredBranches(in repo: GitRepo) -> [GitBranch] {
        let q = query.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard !q.isEmpty else { return repo.branches }
        return repo.branches.filter { $0.name.lowercased().contains(q) }
    }

    @ViewBuilder
    private func branchRow(_ branch: GitBranch, in repo: GitRepo) -> some View {
        let occupied = branch.worktreePath != nil
        Button {
            switchTo(branch, in: repo)
        } label: {
            HStack(spacing: 6) {
                Image(systemName: branch.isHead ? "checkmark" : "arrow.triangle.branch")
                    .font(.system(size: 11))
                    .foregroundStyle(branch.isHead ? Ink.mint : Ink.secondary)
                    .frame(width: 14)
                Text(branch.name)
                    .font(.system(size: 12, design: .monospaced))
                    .lineLimit(1)
                    .truncationMode(.middle)
                Spacer()
                if occupied {
                    Text("worktree")
                        .font(.caption2)
                        .foregroundStyle(Ink.amber)
                }
            }
            .padding(.horizontal, 6)
            .padding(.vertical, 4)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(busy || branch.isHead || occupied)
        .opacity(occupied ? 0.55 : 1)
    }

    private func switchTo(_ branch: GitBranch, in repo: GitRepo) {
        busy = true
        Task {
            defer { busy = false }
            await model.attempt {
                try await model.workspace.git.switchBranch(in: repo, to: branch)
            }
            if model.problem == nil {
                model.showingBranchSwitcher = false
                model.scheduleGitHunkUpdate(immediate: true)
            }
        }
    }

    private func createBranch(in repo: GitRepo) {
        let name = newBranchName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !name.isEmpty else { return }
        busy = true
        Task {
            defer { busy = false }
            await model.attempt {
                try await model.workspace.git.createBranch(in: repo, named: name)
            }
            if model.problem == nil {
                newBranchName = ""
                creatingBranch = false
                model.showingBranchSwitcher = false
                model.scheduleGitHunkUpdate(immediate: true)
            }
        }
    }
}
