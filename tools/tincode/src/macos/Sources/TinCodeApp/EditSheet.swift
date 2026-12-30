import EditorModels
import SwiftUI
import TinCodeCore
import TinCodeKit

/// Changes to several files, from a new name or a code action until the reader agrees.
@MainActor @Observable final class EditReview {
    enum Step {
        /// The reader types the new name.
        case naming
        case asking
        case reviewing(EditPlan)
        case applying
        /// Nothing more can be done.
        case failed(String)
    }

    let title: String
    let server: LanguageServer
    /// The new name. Nil for a code action.
    var name: String?
    fileprivate(set) var step: Step
    /// Something that the reader should know.
    fileprivate(set) var notice: String?
    /// Why the last name was refused.
    fileprivate(set) var refusal: String?
    @ObservationIgnored fileprivate let ask: (String) async throws -> EditPlan
    @ObservationIgnored fileprivate var task: Task<Void, Never>?

    init(
        title: String, server: LanguageServer, name: String, ask: @escaping (String) async throws -> EditPlan
    ) {
        self.title = title
        self.server = server
        self.name = name
        self.ask = ask
        step = .naming
    }

    init(title: String, server: LanguageServer, plan: EditPlan) {
        self.title = title
        self.server = server
        step = .reviewing(plan)
        ask = { _ in throw EditPlan.Stale() }
    }
}

extension WindowModel {
    func renameSymbol(in file: OpenFile) async {
        await editor.flush()
        guard workspace.selected === file, sheet == nil, let server = workspace.languages.server(of: file) else { return }
        let old = file.buffer.wordAtCursor, position = cursor
        guard !old.isEmpty else { return problem = "Put the cursor on a name to rename it." }
        let review = EditReview(title: "Rename \(old)", server: server, name: old) { [workspace] name in
            try await workspace.renaming(old, in: file, at: position, to: name)
        }
        if workspace.roots.count > 1 {
            review.notice = "Only \(Paths.name(server.root)) is searched, not the other folders of this window."
        }
        sheet = .edit(review)
    }

    func showActions(in file: OpenFile) async {
        await editor.flush()
        guard let server = workspace.languages.server(of: file) else { return }
        let version = file.buffer.version, actions = await server.actions(in: file, at: cursor)
        guard workspace.selected === file, file.buffer.version == version, sheet == nil else { return }
        if actions.isEmpty { return problem = "There is no quick fix here." }
        picker = PickerModel(title: "Quick Fix", command: .quickFix) { [weak self] query in
            actions.filter { query.isEmpty || $0.title.localizedCaseInsensitiveContains(query) }.map { action in
                .init(title: action.title, icon: action.isPreferred ? "star" : "wrench") {
                    await self?.perform(action, in: file, version, server)
                }
            }
        }
    }

    /// Changes in only this file need no preview, because one undo takes them back.
    private func perform(_ action: CodeAction, in file: OpenFile, _ version: Int, _ server: LanguageServer) async {
        do {
            guard file.buffer.version == version else { throw EditPlan.Stale() }
            let plan = try await workspace.effect(of: action, in: file)
            if plan.files.map(\.path) == [file.path] {
                try await workspace.apply(plan)
            } else if !plan.files.isEmpty {
                sheet = .edit(EditReview(title: action.title, server: server, plan: plan))
            }
            problem = nil
        } catch is EditPlan.Stale {
            problem = "The code has changed. Choose the quick fix again."
        } catch { problem = error.localizedDescription }
    }

    /// The main button of the sheet.
    func proceed(with review: EditReview) {
        switch review.step {
        case .naming: ask(review)
        case .reviewing(let plan):
            review.step = .applying
            review.task = Task { await apply(plan, of: review) }
        case .asking, .applying: break
        case .failed: sheet = nil
        }
    }

    private func ask(_ review: EditReview) {
        guard let name = review.name?.trimmingCharacters(in: .whitespaces), !name.isEmpty else { return }
        review.step = .asking
        review.refusal = nil
        review.task = Task {
            do {
                let plan = try await review.ask(name)
                if Task.isCancelled { return }
                if plan.files.isEmpty { throw EmptyPlan() }
                review.step = .reviewing(plan)
            } catch let error as EditPlan.Moved {
                review.notice = nil
                review.step = .failed(error.localizedDescription)
            } catch {
                if Task.isCancelled { return }
                review.refusal = error.localizedDescription
                review.step = .naming
            }
        }
    }

    private struct EmptyPlan: LocalizedError { let errorDescription: String? = "There is nothing to change." }

    private func apply(_ plan: EditPlan, of review: EditReview) async {
        do {
            try await workspace.apply(plan)
            sheet = nil
            focusEditor()
        } catch is EditPlan.Stale {
            if review.name == nil { return review.step = .failed("A file has changed. Choose the action again.") }
            review.notice = "A file has changed, so this is a new preview. Nothing was renamed yet."
            ask(review)
        } catch { review.step = .failed(error.localizedDescription) }
    }

    /// Escape and the button beside the main one. Changes that have begun go on.
    func cancel(_ review: EditReview) {
        if case .applying = review.step { return }
        review.task?.cancel()
        sheet = nil
    }
}

struct EditSheet: View {
    let model: WindowModel
    @Bindable var review: EditReview
    @State private var selection: String?
    @FocusState private var hasFocus: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(review.title).font(Ink.heading(18))
            if review.name != nil {
                TextField("New name", text: Binding { review.name ?? "" } set: { review.name = $0 })
                    .textFieldStyle(.roundedBorder).monospaced().focused($hasFocus).disabled(!isNaming)
            }
            if let refusal = review.refusal {
                Text(refusal).foregroundStyle(Ink.coral).textSelection(.enabled)
                    .fixedSize(horizontal: false, vertical: true)
            }
            content
            if let notice = review.notice {
                Label(notice, systemImage: "info.circle").foregroundStyle(Ink.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            buttons
        }
        .padding(18).frame(width: 640).foregroundStyle(Ink.text).tint(Ink.sky).background(Ink.canvas)
        .onExitCommand { model.cancel(review) }
        .onAppear { hasFocus = true }
        .onChange(of: isNaming) { _, isNaming in if isNaming { hasFocus = true } }
    }

    private var isNaming: Bool { if case .naming = review.step { true } else { false } }

    @ViewBuilder private var content: some View {
        switch review.step {
        case .naming: EmptyView()
        case .asking: wait(review.server.progress ?? "Searching…")
        case .applying: wait("Changing the files…")
        case .reviewing(let plan):
            let places = plan.files.reduce(0) { $0 + $1.matches.count }
            Text("\(places) \(places == 1 ? "place" : "places") in \(plan.files.count) \(plan.files.count == 1 ? "file" : "files")")
                .foregroundStyle(Ink.secondary)
            MatchList(model: model, files: plan.files, selection: $selection)
                .frame(height: 320).background(Ink.surface, in: RoundedRectangle(cornerRadius: 6))
        case .failed(let reason): ScrollView { Text(reason).textSelection(.enabled) }.frame(maxHeight: 320)
        }
    }

    private func wait(_ text: String) -> some View {
        HStack(spacing: 8) {
            ProgressView().controlSize(.small)
            Text(text).monospacedDigit().foregroundStyle(Ink.secondary)
        }
    }

    /// What the main button does now.
    private var next: String? {
        switch review.step {
        case .naming: "Preview"
        case .reviewing: "Change \(review.name == nil ? "Files" : "Name")"
        case .failed: "Close"
        case .asking, .applying: nil
        }
    }

    private var buttons: some View {
        HStack {
            Spacer()
            SheetButton(title: "Cancel", command: .done) { model.cancel(review) }
            if let next {
                SheetButton(title: next, command: SheetCommand(.return, modifiers: [])) { model.proceed(with: review) }
            }
        }
    }
}
