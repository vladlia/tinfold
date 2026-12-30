import Foundation

/// The languages with their file endings and servers. The reader's own file and the workspace file extend the
/// built-in table.
struct LanguageTable {
    /// What a file says about one language. Without a value, the one from the layer before counts.
    struct Entry {
        var extensions: [String]?
        var command: [String]?
        /// JSON with sorted keys, so that two equal options are equal texts.
        var options: String?
    }

    /// Where a candidate command/options came from, for explicit trust decisions.
    enum Provenance: Equatable, Sendable {
        case builtIn
        case userConfig
        case workspaceConfig
        case detectedExecutable
        case detectedOptions
    }

    /// A server that can be used, if it is there and the reader allows it.
    struct Candidate: Equatable {
        let command: [String]
        let options: String?
        let provenance: Provenance
        var isFromWorkspace: Bool { provenance == .workspaceConfig }
    }

    /// File endings, or whole names of files that have none. The servers come in the order of preference. One with a
    /// relative path is inside the root.
    private static let builtIn: [String: (extensions: [String], commands: [[String]])] = [
        "tinfold": (["tin"], [["build/lsp/tinfold-lsp"], ["tinfold-lsp"], ["~/.tinfold/bin/tinfold-lsp"]]),
        "c": (["c", "h"], [["clangd"]]), "cpp": (["cc", "cpp", "cxx", "hh", "hpp", "mm", "m"], [["clangd"]]),
        "css": (["css"], [["vscode-css-language-server", "--stdio"]]), "dockerfile": (["dockerfile"], []),
        "go": (["go"], [["gopls"]]), "html": (["html", "htm"], [["vscode-html-language-server", "--stdio"]]),
        "javascript": (["js", "mjs", "cjs"], [typescript]), "javascriptreact": (["jsx"], [typescript]),
        "json": (["json", "jsonc", "tincode-workspace"], [["vscode-json-language-server", "--stdio"]]),
        "markdown": (["md", "markdown"], []),
        "python": (["py", "pyi"], [["pyright-langserver", "--stdio"], ["pylsp"]]),
        "ruby": (["rb", "gemfile", "rakefile"], [["ruby-lsp"]]), "rust": (["rs"], [["rust-analyzer"]]),
        "shellscript": (["sh", "bash", "zsh"], [["bash-language-server", "start"]]),
        "swift": (["swift"], [["sourcekit-lsp"]]), "toml": (["toml"], []),
        "typescript": (["ts", "mts", "cts"], [typescript]), "typescriptreact": (["tsx"], [typescript]),
        "yaml": (["yaml", "yml"], [["yaml-language-server", "--stdio"]]),
    ]
    private static let typescript = ["typescript-language-server", "--stdio"]

    private let user: [String: Entry]
    private let workspace: [String: Entry]
    private let byEnding: [String: String]

    init(user: [String: Entry] = [:], workspace: [String: Entry] = [:]) {
        self.user = user
        self.workspace = workspace
        var byEnding: [String: String] = [:]
        let builtIn = Self.builtIn.mapValues { Entry(extensions: $0.extensions) }
        for layer in [builtIn, user, workspace] {
            for (language, entry) in layer {
                guard let endings = entry.extensions else { continue }
                byEnding = byEnding.filter { $0.value != language }
                for ending in endings { byEnding[ending.lowercased()] = language }
            }
        }
        self.byEnding = byEnding
    }

    func language(of path: String) -> String {
        let ending = Paths.name(path).lowercased().split(separator: ".").last.map(String.init) ?? ""
        return byEnding[ending] ?? "plaintext"
    }

    /// In the order of preference. Optional `detected` project supplies repo-local toolchain/options.
    func servers(for language: String, detected: ResolvedProject? = nil) -> [Candidate] {
        let user = user[language], builtIn = Self.builtIn[language]?.commands ?? []
        var normal: [Candidate] = []
        if let userCmd = user?.command {
            normal.append(Candidate(command: userCmd, options: user?.options, provenance: .userConfig))
        }
        if let detected {
            let mergedOptions = user?.options ?? detected.inferredOptions
            if let exe = detected.toolchainExecutable {
                normal.append(Candidate(
                    command: [exe] + detected.toolchainArguments, options: mergedOptions,
                    provenance: .detectedExecutable))
            }
            if user?.options == nil, let inferred = detected.inferredOptions {
                normal += builtIn.map {
                    Candidate(command: $0, options: inferred, provenance: .detectedOptions)
                }
            }
        }
        normal += builtIn.map { Candidate(command: $0, options: user?.options, provenance: .builtIn) }
        guard let entry = workspace[language], entry.command != nil || entry.options != nil else { return normal }
        let baseCommands = entry.command.map { [$0] } ?? ((user?.command.map { [$0] } ?? []) + builtIn)
        return baseCommands.map {
            Candidate(command: $0, options: entry.options ?? user?.options, provenance: .workspaceConfig)
        } + normal
    }

    // MARK: - Files

    /// The entries of the reader's own file. Empty if there is none.
    static func read(_ file: String) throws -> [String: Entry] {
        guard let data = FileManager.default.contents(atPath: file) else { return [:] }
        return try entries((try? JSONSerialization.jsonObject(with: data)) ?? "", in: file)
    }

    static func entries(_ json: Any, in file: String) throws -> [String: Entry] {
        guard let languages = json as? [String: [String: Any]] else {
            throw Problem("\(Paths.name(file)) needs an object for each language.")
        }
        return try languages.reduce(into: [:]) { entries, item in
            func list(_ key: String) throws -> [String]? {
                guard let value = item.value[key] else { return nil }
                guard let list = value as? [String], !list.isEmpty else {
                    throw Problem("\(Paths.name(file)): \"\(key)\" of \(item.key) must be a list of texts.")
                }
                return list
            }
            let options = try item.value["initializationOptions"].map {
                try JSONSerialization.data(
                    withJSONObject: $0, options: [.sortedKeys, .withoutEscapingSlashes, .fragmentsAllowed])
            }
            entries[item.key] = Entry(
                extensions: try list("extensions"), command: try list("command"),
                options: options.map { String(decoding: $0, as: UTF8.self) })
        }
    }
}

/// A program to run as a language server.
public struct Launch: Hashable, Codable, Sendable {
    /// An absolute path.
    public let program: String
    public let arguments: [String]
    /// JSON for the server.
    public let options: String?

    public var command: String { ([program] + arguments).joined(separator: " ") }
}

extension LanguageTable.Candidate {
    /// Whether the program is named by its place in the root, so that it can come from a downloaded repository.
    private var isInRoot: Bool { command[0].contains("/") && !command[0].hasPrefix("/") && !command[0].hasPrefix("~") }
    var needsTrust: Bool {
        switch provenance {
        case .workspaceConfig, .detectedExecutable, .detectedOptions: true
        case .builtIn, .userConfig: isInRoot
        }
    }

    /// Nil if the program isn't there. `folders` are those of `$PATH`.
    func launch(in root: String, _ folders: [String]) -> Launch? {
        let name = (command[0] as NSString).expandingTildeInPath
        let paths =
            name.hasPrefix("/") ? [name] : isInRoot ? [Paths.join(root, name)] : folders.map { Paths.join($0, name) }
        var isFolder: ObjCBool = false
        return paths.first {
            FileManager.default.isExecutableFile(atPath: $0)
                && FileManager.default.fileExists(atPath: $0, isDirectory: &isFolder) && !isFolder.boolValue
        }.map { Launch(program: $0, arguments: Array(command.dropFirst()), options: options) }
    }
}
