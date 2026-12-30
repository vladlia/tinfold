import EditorModels
import SwiftUI
import TinCodeCore
import TinCodeKit

/// A diagnostic and its file.
struct FileProblem: Identifiable {
    let path: String
    /// The one that found it.
    let server: LanguageServer
    let index: Int
    let diagnostic: EditorDiagnostic
    var id: String { "\(path):\(index)" }
}

extension WindowModel {
    /// What the servers say about all files, from the top of each one to its end. Hints only show in the editor.
    var problems: [(path: String, items: [FileProblem])] {
        // Two servers can report on one file.
        let reports = workspace.languages.servers.flatMap { server in
            server.reports.map { (path: $0, server: server, diagnostics: $1.diagnostics) }
        }
        return Dictionary(grouping: reports, by: \.path).map { path, reports in
            let found = reports.flatMap { report in report.diagnostics.map { (server: report.server, item: $0) } }
                .filter { $0.item.severity != .hint }
                .sorted { $0.item.range.start < $1.item.range.start }
            let items = found.enumerated().map {
                FileProblem(path: path, server: $1.server, index: $0, diagnostic: $1.item)
            }
            return (path, items)
        }.filter { !$0.items.isEmpty }.sorted { $0.path < $1.path }
    }

    func problemCount(_ severity: EditorDiagnostic.Severity) -> Int {
        workspace.languages.servers.flatMap(\.reports.values)
            .reduce(0) { $0 + $1.diagnostics.count { $0.severity == severity } }
    }
}

struct ProblemsPane: View {
    @Bindable var model: WindowModel
    @State private var selection: String?
    @FocusState private var hasFocus: Bool

    var body: some View {
        let problems = model.problems
        VStack(spacing: 0) {
            HStack {
                Text("Problems").font(.headline)
                Keycap(keys: AppCommand.problems.keys)
                Spacer()
            }.padding(.horizontal, 12).frame(height: 32)
            Divider().overlay(Ink.border)
            if problems.isEmpty {
                Text("No problems found").foregroundStyle(Ink.secondary)
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                list(problems)
            }
        }
        .background(Ink.surface)
        .onAppear { hasFocus = model.pane == .problems }
        .onChange(of: model.pane) { _, pane in hasFocus = pane == .problems }
    }

    private func list(_ problems: [(path: String, items: [FileProblem])]) -> some View {
        List(selection: $selection) {
            ForEach(problems, id: \.path) { path, items in
                Section(model.shortPath(path)) { ForEach(items) { ProblemRow(problem: $0) } }
            }.listRowSeparator(.hidden)
        }
        .listStyle(.sidebar).scrollContentBackground(.hidden)
        .focused($hasFocus)
        .contextMenu(forSelectionType: String.self) { _ in } primaryAction: { open($0.first, problems) }
        .onKeyPress(.return) {
            open(selection, problems)
            return .handled
        }
        .onExitCommand { model.perform(.problems) }
    }

    private func open(_ id: String?, _ problems: [(path: String, items: [FileProblem])]) {
        guard let problem = problems.lazy.flatMap(\.items).first(where: { $0.id == id }) else { return }
        Task { await model.open(problem) }
    }
}

private struct ProblemRow: View {
    let problem: FileProblem

    var body: some View {
        let start = problem.diagnostic.range.start
        HStack(alignment: .firstTextBaseline, spacing: 8) {
            SeverityIcon(severity: problem.diagnostic.severity)
            Text(problem.diagnostic.message).lineLimit(2)
            if let code = problem.diagnostic.code { Text(code).font(.caption).foregroundStyle(Ink.secondary) }
            Spacer()
            Text("\(start.line + 1):\(start.character + 1)").monospacedDigit().foregroundStyle(Ink.secondary)
        }.help(problem.diagnostic.message)
    }
}

struct SeverityIcon: View {
    let severity: EditorDiagnostic.Severity

    var body: some View {
        switch severity {
        case .error: Image(systemName: "xmark.octagon.fill").foregroundStyle(Ink.coral).accessibilityLabel("Error")
        case .warning:
            Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(Ink.amber).accessibilityLabel("Warning")
        case .information, .hint:
            Image(systemName: "info.circle.fill").foregroundStyle(Ink.sky).accessibilityLabel("Information")
        }
    }
}
