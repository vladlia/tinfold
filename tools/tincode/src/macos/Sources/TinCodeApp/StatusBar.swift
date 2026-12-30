import EditorModels
import SwiftUI
import TinCodeCore
import TinCodeKit

struct StatusBar: View {
    let model: WindowModel

    var body: some View {
        HStack(spacing: 16) {
            if let file = model.workspace.selected { ServerState(model: model, file: file) }
            ProblemCounts(model: model)
            if let search = model.uses, search.isRunning || model.drawer != .uses { SearchState(model: model, search: search) }
            Spacer()
            if let file = model.workspace.selected {
                if let mode = model.vimMode { Text(mode.uppercased()).fontWeight(.semibold).foregroundStyle(Ink.sky) }
                Text("Ln \(model.place.line), Col \(model.place.column)").monospacedDigit()
                Text(file.buffer.language)
            }
        }
        .buttonStyle(.plain).font(.system(size: 11.5)).foregroundStyle(Ink.secondary)
        .padding(.horizontal, 12).frame(height: 26)
        .background(Ink.surface).overlay(alignment: .top) { Ink.border.frame(height: 1) }
    }
}

/// A search goes on when another pane takes its place. A click brings its own pane back.
private struct SearchState: View {
    let model: WindowModel
    let search: UseSearch

    var body: some View {
        HStack(spacing: 6) {
            if search.isRunning { ProgressView().controlSize(.mini) }
            Button { model.openUses() } label: { Text(text).monospacedDigit().lineLimit(1) }
                .help("Show the \(search.title)")
            if search.isRunning { Button("Stop") { search.stop() }.foregroundStyle(Ink.sky) }
        }
    }

    private var text: String {
        search.isRunning ? search.server.progress ?? search.title : "\(search.title): \(search.count)"
    }
}

/// A view of its own, so that a move of the cursor doesn't count the problems again.
/// Hides error/warning icons whenever their count is zero.
private struct ProblemCounts: View {
    let model: WindowModel

    var body: some View {
        let errors = model.problemCount(.error)
        let warnings = model.problemCount(.warning)
        if errors > 0 || warnings > 0 {
            Button { model.perform(.problems) } label: {
                HStack(spacing: 5) {
                    if errors > 0 {
                        SeverityIcon(severity: .error)
                        Text("\(errors)").monospacedDigit()
                    }
                    if warnings > 0 {
                        SeverityIcon(severity: .warning)
                        Text("\(warnings)").monospacedDigit()
                    }
                    Keycap(keys: AppCommand.problems.keys)
                }
            }.help(AppCommand.problems.hint)
        }
    }
}

/// Shows how the server of a file is, and on a click what it wrote.
private struct ServerState: View {
    let model: WindowModel
    let file: OpenFile
    @State private var showsDetails = false

    /// A word, its color and what there is to say about it.
    private var summary: (word: String, color: Color, details: String) {
        switch model.workspace.languages.status(of: file) {
        case .unavailable(let reason): return ("not found", Ink.secondary, reason)
        case .choosing: return ("starting", Ink.amber, "TinCode looks for a server.")
        case .server(let server):
            switch server.state {
            case .starting: return ("starting", Ink.amber, server.launch.command)
            case .ready: return ("ready", Ink.mint, server.launch.command)
            case .failed(let reason): return ("error", Ink.coral, "\(reason)\n\(server.launch.command)")
            }
        }
    }

    var body: some View {
        let summary = summary
        Button { showsDetails.toggle() } label: {
            HStack(spacing: 6) {
                Circle().fill(summary.color).frame(width: 7, height: 7)
                Text("Server \(summary.word)")
            }
        }
        .help(summary.details)
        .popover(isPresented: $showsDetails, arrowEdge: .top) {
            VStack(alignment: .leading, spacing: 10) {
                if let projectRoot = model.workspace.languages.projectRoot(of: file) {
                    let eco = model.workspace.languages.ecosystem(of: file).map { " (\($0.displayName))" } ?? ""
                    Text("Project: \(model.shortPath(projectRoot))\(eco)")
                        .font(.system(size: 11.5, weight: .medium)).foregroundStyle(Ink.sky)
                }
                Text(summary.details).textSelection(.enabled).fixedSize(horizontal: false, vertical: true)
                if let log = model.workspace.languages.server(of: file)?.log, !log.isEmpty {
                    ScrollView {
                        Text(log).font(.system(size: 11, design: .monospaced)).textSelection(.enabled)
                            .frame(maxWidth: .infinity, alignment: .leading)
                    }.defaultScrollAnchor(.bottom).frame(height: 180)
                }
                Button("Restart") { model.workspace.languages.restart(for: file) }
            }.padding(14).frame(width: 460, alignment: .leading)
                .zoomed(by: model.settings.zoom)
        }
    }
}
