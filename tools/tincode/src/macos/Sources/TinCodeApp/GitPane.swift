import AppKit
import SwiftUI
import TinCodeCore
import TinCodeKit

/// Git sidebar pane: multi-repo status, commit box, stage/unstage/discard, and lazy-loaded commit history.
struct GitPane: View {
    @Bindable var model: WindowModel

    var body: some View {
        ScrollView {
            LazyVStack(alignment: .leading, spacing: 10) {
                if let reason = model.workspace.git.unavailabilityReason {
                    VStack(alignment: .leading, spacing: 6) {
                        Label("Git Unavailable", systemImage: "exclamationmark.triangle")
                            .font(.subheadline.bold())
                            .foregroundStyle(Ink.amber)
                        Text(reason).font(.caption).foregroundStyle(Ink.secondary)
                    }
                    .padding(12)
                } else if model.workspace.git.repos.isEmpty {
                    Text("No Git repositories in this workspace.")
                        .font(.caption)
                        .foregroundStyle(Ink.secondary)
                        .padding(12)
                } else {
                    ForEach(model.workspace.git.repos) { repo in
                        RepoSectionView(model: model, repo: repo)
                    }
                }
            }
            .padding(8)
        }
        .background(Ink.surface)
    }
}

private struct RepoSectionView: View {
    @Bindable var model: WindowModel
    let repo: GitRepo
    @State private var expanded = true
    @State private var showHistory = false
    @State private var expandedCommits: Set<String> = []
    @State private var discardTarget: GitChangedFile?

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            header
            if expanded {
                if !repo.isTrusted {
                    trustBanner
                } else {
                    if let err = repo.lastError {
                        Text(err).font(.caption).foregroundStyle(Ink.coral).padding(.horizontal, 4)
                    }
                    if repo.operationState != .none {
                        HStack(spacing: 6) {
                            Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(Ink.amber)
                            Text("\(repo.operationState.label) in progress")
                                .font(.caption.bold()).foregroundStyle(Ink.amber)
                        }
                        .padding(6)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(Ink.amber.opacity(0.14), in: RoundedRectangle(cornerRadius: 6))
                    }

                    CommitBoxView(model: model, repo: repo)

                    if !repo.conflicted.isEmpty {
                        fileGroup(title: "Conflicts", files: repo.conflicted, tint: Ink.coral)
                    }
                    if !repo.staged.isEmpty {
                        fileGroup(title: "Staged Changes", files: repo.staged, tint: Ink.mint)
                    }
                    if !repo.unstaged.isEmpty {
                        fileGroup(title: "Changes", files: repo.unstaged, tint: Ink.amber, showStageAll: true)
                    }
                    if !repo.untracked.isEmpty {
                        fileGroup(title: "Untracked", files: repo.untracked, tint: Ink.mint)
                    }
                    if repo.totalChangeCount == 0 {
                        Text("Working tree clean")
                            .font(.caption)
                            .foregroundStyle(Ink.secondary)
                            .padding(.horizontal, 6)
                            .padding(.vertical, 2)
                    }

                    historySection
                }
            }
        }
        .padding(8)
        .background(Ink.canvas.opacity(0.55), in: RoundedRectangle(cornerRadius: 8))
        .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(Ink.border, lineWidth: 1))
        .alert(
            discardTarget?.section == .untracked ? "Move Untracked File to Trash?" : "Discard Changes?",
            isPresented: Binding(get: { discardTarget != nil }, set: { if !$0 { discardTarget = nil } }),
            presenting: discardTarget
        ) { file in
            Button(file.section == .untracked ? "Move to Trash" : "Discard Changes", role: .destructive) {
                Task {
                    await model.attempt { try await model.workspace.git.discardFile(in: repo, file: file) }
                    model.scheduleGitHunkUpdate(immediate: true)
                }
            }
            Button("Cancel", role: .cancel) {}
        } message: { file in
            let fullPath = Paths.join(repo.root, file.repoPath)
            let hasUnsaved = model.workspace.tabs.contains {
                (Paths.canonical($0.path) ?? $0.path) == (Paths.canonical(fullPath) ?? fullPath) && $0.hasUnsavedText
            }
            if file.section == .untracked {
                Text(hasUnsaved
                    ? "\(file.repoPath) has unsaved edits in the editor and will be moved to Trash."
                    : "\(file.repoPath) will be moved to Trash.")
            } else {
                Text(hasUnsaved
                    ? "Discard unstaged changes to \(file.repoPath)? Unsaved edits in the editor will also be discarded."
                    : "Discard unstaged changes to \(file.repoPath)? Staged changes are preserved.")
            }
        }
    }

    private var header: some View {
        HStack(spacing: 6) {
            Button { expanded.toggle() } label: {
                HStack(spacing: 5) {
                    Image(systemName: "chevron.right")
                        .font(.caption2.bold())
                        .rotationEffect(.degrees(expanded ? 90 : 0))
                    Text(repo.name).font(.system(size: 12, weight: .semibold)).lineLimit(1)
                    if repo.isTrusted {
                        Text(repo.head.displayName)
                            .font(.system(size: 10.5, design: .monospaced))
                            .foregroundStyle(Ink.secondary)
                            .padding(.horizontal, 5)
                            .padding(.vertical, 1)
                            .background(Ink.control, in: Capsule())
                            .lineLimit(1)
                    }
                }
            }.buttonStyle(.plain)
            Spacer()
            if repo.isTrusted {
                Button {
                    Task { await model.workspace.git.refresh(repo) }
                } label: {
                    Image(systemName: "arrow.clockwise").font(.caption)
                }.buttonStyle(.borderless).help("Refresh \(repo.name)")
            }
        }
    }

    @ViewBuilder
    private var trustBanner: some View {
        VStack(alignment: .leading, spacing: 6) {
            switch repo.trustState {
            case .ownershipError(let msg):
                Text("Git refused this repository due to directory ownership.")
                    .font(.caption.bold()).foregroundStyle(Ink.coral)
                Text(msg).font(.caption2).foregroundStyle(Ink.secondary).lineLimit(4)
            case .denied, .unknown:
                Text("Repository not trusted. Trust it to view Git status, diffs, and history.")
                    .font(.caption).foregroundStyle(Ink.secondary)
                Button("Trust Repository…") {
                    Task { await model.workspace.git.trustRepository(repo) }
                }.controlSize(.small)
            case .trusted:
                EmptyView()
            }
        }
        .padding(8)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(Ink.amber.opacity(0.1), in: RoundedRectangle(cornerRadius: 6))
    }

    @ViewBuilder
    private func fileGroup(title: String, files: [GitChangedFile], tint: Color, showStageAll: Bool = false) -> some View {
        let inside = files.filter { !$0.outsideWorkspace }
        let outside = files.filter { $0.outsideWorkspace }

        VStack(alignment: .leading, spacing: 3) {
            HStack {
                Text("\(title) (\(files.count))")
                    .font(.caption.bold())
                    .foregroundStyle(Ink.secondary)
                Spacer()
                if showStageAll {
                    Button {
                        Task {
                            await model.attempt { try await model.workspace.git.stageAll(in: repo) }
                            model.scheduleGitHunkUpdate(immediate: true)
                        }
                    } label: {
                        Image(systemName: "plus").font(.caption)
                    }.buttonStyle(.borderless).help("Stage All Changes")
                }
            }
            .padding(.horizontal, 4)

            ForEach(inside) { file in
                fileRow(file, tint: tint)
            }
            if !outside.isEmpty {
                Text("Outside Workspace (\(outside.count))")
                    .font(.caption2.bold())
                    .foregroundStyle(Ink.secondary.opacity(0.8))
                    .padding(.horizontal, 6)
                    .padding(.top, 2)
                ForEach(outside) { file in
                    fileRow(file, tint: tint)
                }
            }
        }
    }

    private func fileRow(_ file: GitChangedFile, tint: Color) -> some View {
        HStack(spacing: 6) {
            Button {
                openDiff(for: file)
            } label: {
                HStack(spacing: 5) {
                    Text(file.kind.rawValue)
                        .font(.system(size: 10.5, weight: .bold, design: .monospaced))
                        .foregroundStyle(tint)
                        .frame(width: 12)
                    VStack(alignment: .leading, spacing: 0) {
                        Text(file.fileName).font(.system(size: 12)).lineLimit(1).truncationMode(.middle)
                        if !file.folder.isEmpty {
                            Text(file.folder).font(.caption2).foregroundStyle(Ink.secondary).lineLimit(1).truncationMode(.head)
                        }
                    }
                    Spacer(minLength: 4)
                }
                .contentShape(Rectangle())
            }.buttonStyle(.plain)

            switch file.section {
            case .staged:
                Button {
                    Task {
                        await model.attempt { try await model.workspace.git.unstageFile(in: repo, file: file) }
                        model.scheduleGitHunkUpdate(immediate: true)
                    }
                } label: {
                    Image(systemName: "minus").font(.caption)
                }.buttonStyle(.borderless).help("Unstage")
            case .unstaged, .untracked:
                Button {
                    discardTarget = file
                } label: {
                    Image(systemName: "arrow.uturn.backward").font(.caption)
                }
                .buttonStyle(.borderless)
                .disabled(file.isDirectory)
                .help(file.section == .untracked ? "Move to Trash" : "Discard Changes")
                Button {
                    Task {
                        await model.attempt { try await model.workspace.git.stageFile(in: repo, file: file) }
                        model.scheduleGitHunkUpdate(immediate: true)
                    }
                } label: {
                    Image(systemName: "plus").font(.caption)
                }.buttonStyle(.borderless).help("Stage")
            case .conflicted:
                EmptyView()
            }
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 3)
        .background(Ink.surface.opacity(0.45), in: RoundedRectangle(cornerRadius: 4))
        .help(file.repoPath)
    }

    private func openDiff(for file: GitChangedFile) {
        Task {
            switch file.section {
            case .staged:
                await model.openStagedDiff(for: repo, file: file)
            case .unstaged:
                await model.openWorkingDiff(for: repo, file: file)
            case .untracked, .conflicted:
                let fullPath = Paths.join(repo.root, file.repoPath)
                await model.open(fullPath, preview: false)
                model.pane = .editor
            }
        }
    }

    private var historySection: some View {
        VStack(alignment: .leading, spacing: 4) {
            Button {
                showHistory.toggle()
                if showHistory && repo.history.isEmpty {
                    Task { await model.attempt { try await model.workspace.git.loadMoreHistory(for: repo) } }
                }
            } label: {
                HStack(spacing: 5) {
                    Image(systemName: "chevron.right")
                        .font(.caption2.bold())
                        .rotationEffect(.degrees(showHistory ? 90 : 0))
                    Text("Commit History").font(.caption.bold()).foregroundStyle(Ink.secondary)
                    Spacer()
                }
                .padding(.horizontal, 4)
                .padding(.top, 4)
            }.buttonStyle(.plain)

            if showHistory {
                if repo.history.isEmpty {
                    Text("No commits yet").font(.caption).foregroundStyle(Ink.secondary).padding(.horizontal, 8)
                } else {
                    ForEach(repo.history) { commit in
                        commitRow(commit)
                    }
                    if repo.hasMoreHistory {
                        Button("Load more…") {
                            Task { await model.attempt { try await model.workspace.git.loadMoreHistory(for: repo) } }
                        }
                        .controlSize(.small)
                        .padding(.horizontal, 6)
                    }
                }
            }
        }
    }

    private func commitRow(_ commit: GitCommit) -> some View {
        let isExpanded = expandedCommits.contains(commit.hash)
        return VStack(alignment: .leading, spacing: 3) {
            Button {
                if isExpanded {
                    expandedCommits.remove(commit.hash)
                } else {
                    expandedCommits.insert(commit.hash)
                    Task {
                        _ = try? await model.workspace.git.loadCommitFiles(for: repo, commitHash: commit.hash)
                    }
                }
            } label: {
                HStack(alignment: .top, spacing: 5) {
                    Image(systemName: "chevron.right")
                        .font(.system(size: 9, weight: .bold))
                        .rotationEffect(.degrees(isExpanded ? 90 : 0))
                        .padding(.top, 3)
                    VStack(alignment: .leading, spacing: 1) {
                        Text(commit.subject).font(.system(size: 11.5)).lineLimit(1)
                        HStack(spacing: 6) {
                            Text(commit.shortHash).font(.system(size: 10, design: .monospaced)).foregroundStyle(Ink.sky)
                            Text(commit.author).font(.caption2).foregroundStyle(Ink.secondary).lineLimit(1)
                        }
                    }
                    Spacer(minLength: 2)
                }
                .padding(.horizontal, 6)
                .padding(.vertical, 3)
                .contentShape(Rectangle())
            }.buttonStyle(.plain)

            if isExpanded, let files = repo.expandedCommitFiles[commit.hash] {
                ForEach(files) { file in
                    Button {
                        Task { await model.openCommitDiff(for: repo, commit: commit, file: file) }
                    } label: {
                        HStack(spacing: 5) {
                            Text(file.kind.rawValue)
                                .font(.system(size: 10, weight: .bold, design: .monospaced))
                                .foregroundStyle(Ink.amber)
                                .frame(width: 12)
                            Text(Paths.name(file.repoPath))
                                .font(.system(size: 11))
                                .lineLimit(1)
                                .truncationMode(.middle)
                            Spacer()
                        }
                        .padding(.leading, 20)
                        .padding(.trailing, 6)
                        .padding(.vertical, 2)
                        .contentShape(Rectangle())
                    }.buttonStyle(.plain)
                }
            }
        }
    }
}

private struct CommitBoxView: View {
    @Bindable var model: WindowModel
    let repo: GitRepo
    @State private var summary = ""
    @State private var bodyText = ""
    @State private var reviewedRevision: GitIndexRevision?
    @State private var isCommitting = false
    @FocusState private var focusedField: Field?

    enum Field { case summary, body }

    private var isStale: Bool {
        guard let reviewed = reviewedRevision, !summary.isEmpty || !bodyText.isEmpty else { return false }
        return reviewed != repo.indexRevision
    }

    private var canCommit: Bool {
        !isCommitting && !summary.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            && !repo.staged.isEmpty && repo.conflicted.isEmpty && !isStale
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            TextField("Commit summary", text: $summary)
                .textFieldStyle(.roundedBorder)
                .font(.system(size: 12))
                .focused($focusedField, equals: .summary)
                .onChange(of: summary) { _, newValue in
                    if !newValue.isEmpty && reviewedRevision == nil {
                        reviewedRevision = repo.indexRevision
                    } else if newValue.isEmpty && bodyText.isEmpty {
                        reviewedRevision = nil
                    }
                }

            TextField("Extended description (optional)", text: $bodyText, axis: .vertical)
                .textFieldStyle(.roundedBorder)
                .font(.system(size: 11.5))
                .lineLimit(2...4)
                .focused($focusedField, equals: .body)

            if isStale {
                HStack(spacing: 6) {
                    Text("Staged changes updated externally.")
                        .font(.caption2).foregroundStyle(Ink.amber)
                    Spacer()
                    Button("Accept") { reviewedRevision = repo.indexRevision }
                        .controlSize(.mini)
                }
            }

            HStack {
                Text("\(repo.staged.count) staged")
                    .font(.caption2)
                    .foregroundStyle(Ink.secondary)
                Spacer()
                Button {
                    performCommit()
                } label: {
                    HStack(spacing: 5) {
                        Text(isCommitting ? "Committing…" : "Commit")
                            .font(.system(size: 11.5, weight: .semibold))
                        Keycap(keys: "⌘↩")
                    }
                }
                .controlSize(.small)
                .disabled(!canCommit)
            }
        }
        .onChange(of: focusedField) { _, field in
            let isFocused = field != nil
            model.commitFieldFocused = isFocused
            if isFocused {
                model.onCommitShortcut = { [self] in
                    if canCommit { performCommit() }
                }
            }
        }
    }

    private func performCommit() {
        guard canCommit else { return }
        let expected = reviewedRevision ?? repo.indexRevision
        let trimmedSummary = summary.trimmingCharacters(in: .whitespacesAndNewlines)
        let trimmedBody = bodyText.trimmingCharacters(in: .whitespacesAndNewlines)
        let message = trimmedBody.isEmpty ? trimmedSummary : "\(trimmedSummary)\n\n\(trimmedBody)"
        isCommitting = true
        Task {
            defer { isCommitting = false }
            await model.attempt {
                try await model.workspace.git.commit(
                    in: repo, message: message, expectedRevision: expected)
            }
            if model.problem == nil {
                summary = ""
                bodyText = ""
                reviewedRevision = nil
                model.scheduleGitHunkUpdate(immediate: true)
            }
        }
    }
}
