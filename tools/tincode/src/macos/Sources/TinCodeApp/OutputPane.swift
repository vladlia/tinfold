import SwiftUI
import TinCodeCore
import TinCodeKit

/// Bottom drawer showing streamed stdout/stderr from `Workspace.runner`.
struct OutputPane: View {
    let model: WindowModel
    @FocusState private var hasFocus: Bool

    var body: some View {
        let runner = model.workspace.runner
        VStack(spacing: 0) {
            HStack(spacing: 10) {
                Text("Output").font(.headline)
                Keycap(keys: AppCommand.output.keys)
                if let target = runner.currentTarget {
                    Text(target.title).font(.system(size: 12, design: .monospaced)).foregroundStyle(Ink.secondary)
                }
                statusBadge(runner.state)
                Spacer()
                Button { model.perform(.run) } label: {
                    HStack(spacing: 5) {
                        Text(runner.isRunning ? "Stop" : "Run")
                        Keycap(keys: AppCommand.run.keys)
                    }
                }.buttonStyle(.borderless)
                Button { model.perform(.runConfig) } label: {
                    HStack(spacing: 5) {
                        Text("Configure")
                        Keycap(keys: AppCommand.runConfig.keys)
                    }
                }.buttonStyle(.borderless)
                Button("Clear") { runner.clear() }.buttonStyle(.borderless)
                Button { model.closeDrawer() } label: {
                    HStack(spacing: 5) {
                        Text("Close")
                        Keycap(keys: "Esc")
                    }
                }.buttonStyle(.borderless)
            }
            .padding(.horizontal, 12)
            .frame(height: 32)
            Divider().overlay(Ink.border)
            ScrollViewReader { scroll in
                ScrollView {
                    VStack(alignment: .leading, spacing: 0) {
                        Text(runner.output.isEmpty ? (runner.isRunning ? "Running…" : "No output") : runner.output)
                            .font(.system(size: 12, design: .monospaced))
                            .foregroundStyle(runner.output.isEmpty ? Ink.secondary : Ink.text)
                            .textSelection(.enabled)
                            .frame(maxWidth: .infinity, alignment: .topLeading)
                            .padding(12)
                        Color.clear.frame(height: 1).id("output-bottom")
                    }
                    .frame(maxWidth: .infinity, alignment: .topLeading)
                }
                .onChange(of: runner.output) { _, _ in
                    scroll.scrollTo("output-bottom", anchor: .bottom)
                }
            }
            .focusable()
            .focusEffectDisabled()
            .focused($hasFocus)
        }
        .background(Ink.surface)
        .onExitCommand { model.closeDrawer() }
        .onAppear { hasFocus = model.pane == .output }
        .onChange(of: model.pane) { _, pane in hasFocus = pane == .output }
    }

    @ViewBuilder
    private func statusBadge(_ state: ProgramRunner.State) -> some View {
        switch state {
        case .idle: EmptyView()
        case .running:
            HStack(spacing: 5) {
                ProgressView().controlSize(.mini)
                Text("Running").font(.caption).foregroundStyle(Ink.amber)
            }
        case .exited(let code):
            Text(code == 0 ? "Exited 0" : "Exited \(code)")
                .font(.caption.weight(.medium))
                .foregroundStyle(code == 0 ? Ink.mint : Ink.coral)
        case .failed(let reason):
            Text(reason).font(.caption).foregroundStyle(Ink.coral).lineLimit(1)
        }
    }
}
