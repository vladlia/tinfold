import SwiftUI
import TinCodeCore
import TinCodeKit

/// Shown when no `main.tin` (or unambiguous entry point) is found, or when invoked via ⇧⌘R.
struct RunConfigSheet: View {
    let model: WindowModel
    @State private var entryFile: String
    @State private var executablePath: String
    @State private var argumentsText: String
    @State private var workingDirectory: String
    @State private var tinFiles: [QuickOpenFile] = []

    init(model: WindowModel) {
        self.model = model
        let existing = model.workspace.runConfiguration
        let defaultRoot = model.workspace.activeComponent?.path ?? model.workspace.roots.first ?? ""
        _entryFile = State(initialValue: existing?.entryFile ?? model.workspace.selected?.path ?? "")
        _executablePath = State(initialValue: existing?.command?.first ?? "")
        let existingArgs = (existing?.command.map { Array($0.dropFirst()) } ?? []) + (existing?.arguments ?? [])
        _argumentsText = State(initialValue: Self.formatArguments(existingArgs))
        _workingDirectory = State(initialValue: existing?.workingDirectory ?? defaultRoot)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack {
                Text("Configure Run").font(Ink.heading(20))
                Spacer()
                Keycap(keys: AppCommand.runConfig.keys)
            }
            Text("Choose an entry file (such as a `.tin` file) or an executable path for this workspace.")
                .font(.system(size: 13))
                .foregroundStyle(Ink.secondary)

            VStack(alignment: .leading, spacing: 6) {
                Text("Entry file").font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                if !tinFiles.isEmpty {
                    Picker("Entry file", selection: $entryFile) {
                        Text("None (use executable)").tag("")
                        ForEach(tinFiles, id: \.path) { file in
                            Text(file.relative).tag(file.path)
                        }
                    }
                    .labelsHidden()
                }
                TextField("/path/to/main.tin", text: $entryFile)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(size: 12.5, design: .monospaced))
            }

            VStack(alignment: .leading, spacing: 6) {
                Text("Executable path (optional, overrides entry file)")
                    .font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                TextField("/usr/bin/swift", text: $executablePath)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(size: 12.5, design: .monospaced))
            }

            VStack(alignment: .leading, spacing: 6) {
                Text("Arguments (quote arguments containing spaces)")
                    .font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                TextField("run \"my arg\"", text: $argumentsText)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(size: 12.5, design: .monospaced))
            }

            VStack(alignment: .leading, spacing: 6) {
                Text("Working directory").font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                TextField("/path/to/project", text: $workingDirectory)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(size: 12.5, design: .monospaced))
            }

            HStack {
                if model.workspace.runConfiguration != nil {
                    Button("Clear") {
                        model.workspace.runConfiguration = nil
                        model.sheet = nil
                    }
                }
                Spacer()
                Button("Cancel") { model.sheet = nil }
                    .keyboardShortcut(.cancelAction)
                Button("Save") { apply(andRun: false) }
                    .disabled(!isValid)
                Button("Save & Run") { apply(andRun: true) }
                    .keyboardShortcut(.defaultAction)
                    .disabled(!isValid)
            }
        }
        .padding(22)
        .frame(width: 520)
        .background(Ink.surface)
        .task {
            let all = await model.workspace.files()
            // Prioritize main.tin and shallower paths; cap picker size for large repos.
            let candidates = all.filter { $0.name.hasSuffix(".tin") }.sorted { a, b in
                let aMain = a.name == "main.tin", bMain = b.name == "main.tin"
                if aMain != bMain { return aMain }
                let aDepth = a.relative.count { $0 == "/" }, bDepth = b.relative.count { $0 == "/" }
                if aDepth != bDepth { return aDepth < bDepth }
                return a.relative < b.relative
            }
            tinFiles = Array(candidates.prefix(100))
            if entryFile.isEmpty, let first = tinFiles.first { entryFile = first.path }
        }
    }

    private var isValid: Bool {
        !workingDirectory.trimmingCharacters(in: .whitespaces).isEmpty
            && (!entryFile.trimmingCharacters(in: .whitespaces).isEmpty
                || !executablePath.trimmingCharacters(in: .whitespaces).isEmpty)
    }

    private func apply(andRun: Bool) {
        let workDir = workingDirectory.trimmingCharacters(in: .whitespaces)
        let entry = entryFile.trimmingCharacters(in: .whitespaces)
        let exe = executablePath.trimmingCharacters(in: .whitespaces)
        let args = Self.parseArguments(argumentsText)
        let resolvedProjectRoot = resolveProjectRoot(entry: exe.isEmpty ? entry : "", workDir: workDir)
        let config = RunConfiguration(
            projectRoot: resolvedProjectRoot,
            entryFile: exe.isEmpty && !entry.isEmpty ? entry : nil,
            command: exe.isEmpty ? nil : [exe],
            arguments: args,
            workingDirectory: workDir)
        Task { await model.saveRunConfiguration(config, andRun: andRun) }
    }

    /// Keeps `projectRoot` tied to the entry's project or active component, independent of `workingDirectory`.
    private func resolveProjectRoot(entry: String, workDir: String) -> String {
        if !entry.isEmpty, let wsRoot = model.workspace.roots.first(where: { Paths.contains($0, entry) }) {
            if let resolved = WorkspaceDetector.resolveProject(for: entry, in: wsRoot, language: "tinfold") {
                return resolved.projectRoot
            }
            return Paths.parent(entry)
        }
        if let active = model.workspace.activeComponent { return active.path }
        return model.workspace.roots.first { Paths.contains($0, workDir) } ?? workDir
    }

    /// Reversible quote-aware argument parser (never invokes a shell).
    static func parseArguments(_ text: String) -> [String] {
        var result: [String] = []
        var current = ""
        var quote: Character?
        var escaping = false
        var hasToken = false
        for ch in text {
            if escaping {
                current.append(ch)
                escaping = false
                hasToken = true
            } else if ch == "\\", quote != "'" {
                escaping = true
            } else if let q = quote {
                if ch == q { quote = nil } else { current.append(ch) }
                hasToken = true
            } else if ch == "\"" || ch == "'" {
                quote = ch
                hasToken = true
            } else if ch.isWhitespace {
                if hasToken {
                    result.append(current)
                    current = ""
                    hasToken = false
                }
            } else {
                current.append(ch)
                hasToken = true
            }
        }
        if escaping { current.append("\\"); hasToken = true }
        if hasToken { result.append(current) }
        return result
    }

    static func formatArguments(_ args: [String]) -> String {
        args.map { arg in
            if arg.isEmpty || arg.contains(where: { $0.isWhitespace || $0 == "\"" || $0 == "'" || $0 == "\\" }) {
                let escaped = arg.replacingOccurrences(of: "\\", with: "\\\\")
                    .replacingOccurrences(of: "\"", with: "\\\"")
                return "\"\(escaped)\""
            }
            return arg
        }.joined(separator: " ")
    }
}
