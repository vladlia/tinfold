import Foundation

/// Supported project ecosystems for generic workspace detection, LSP rooting, and running.
public enum Ecosystem: String, Codable, CaseIterable, Sendable {
    case tinfold
    case swift
    case go
    case rust
    case node
    case python

    public var displayName: String {
        switch self {
        case .tinfold: "Tinfold"
        case .swift: "Swift"
        case .go: "Go"
        case .rust: "Rust"
        case .node: "Node"
        case .python: "Python"
        }
    }
}

/// A detected sub-project, compiler, library, or tool inside a workspace.
public struct WorkspaceComponent: Identifiable, Hashable, Sendable {
    public enum Kind: String, Codable, Sendable {
        case compiler, library, tool, package
    }

    public var id: String { path }
    public let name: String
    public let path: String
    public let relativePath: String
    public let workspaceRoot: String
    public let ecosystem: Ecosystem
    public let kind: Kind

    public init(
        name: String, path: String, relativePath: String, workspaceRoot: String,
        ecosystem: Ecosystem, kind: Kind
    ) {
        self.name = name
        self.path = path
        self.relativePath = relativePath
        self.workspaceRoot = workspaceRoot
        self.ecosystem = ecosystem
        self.kind = kind
    }
}

/// Authoritative project root and repo-local toolchain resolved by walking upward from a file.
public struct ResolvedProject: Equatable, Sendable {
    public let workspaceRoot: String
    public let projectRoot: String
    public let ecosystem: Ecosystem
    /// Canonicalized path to a repo-local language server binary, if discovered.
    public let toolchainExecutable: String?
    public let toolchainArguments: [String]
    /// Sorted-key JSON initializationOptions inferred from the repo (e.g. `home`).
    public let inferredOptions: String?

    public init(
        workspaceRoot: String, projectRoot: String, ecosystem: Ecosystem,
        toolchainExecutable: String? = nil, toolchainArguments: [String] = [], inferredOptions: String? = nil
    ) {
        self.workspaceRoot = workspaceRoot
        self.projectRoot = projectRoot
        self.ecosystem = ecosystem
        self.toolchainExecutable = toolchainExecutable
        self.toolchainArguments = toolchainArguments
        self.inferredOptions = inferredOptions
    }
}

/// Data-driven ecosystem probe definitions.
struct EcosystemProbe: Sendable {
    let ecosystem: Ecosystem
    let languages: Set<String>
    let manifests: [String]
    /// Relative paths inside an ancestor folder that may contain a repo-local LSP executable.
    let localServers: [[String]]

    static let all: [EcosystemProbe] = [
        EcosystemProbe(
            ecosystem: .tinfold,
            languages: ["tinfold"],
            manifests: ["tinfold.json"],
            localServers: [["build/lsp/tinfold-lsp"]]),
        EcosystemProbe(
            ecosystem: .swift,
            languages: ["swift"],
            manifests: ["Package.swift"],
            localServers: []),
        EcosystemProbe(
            ecosystem: .go,
            languages: ["go"],
            manifests: ["go.work", "go.mod"],
            localServers: []),
        EcosystemProbe(
            ecosystem: .rust,
            languages: ["rust"],
            manifests: ["Cargo.toml"],
            localServers: []),
        EcosystemProbe(
            ecosystem: .node,
            languages: ["javascript", "javascriptreact", "typescript", "typescriptreact"],
            manifests: ["package.json"],
            localServers: [["node_modules/.bin/typescript-language-server", "--stdio"]]),
        EcosystemProbe(
            ecosystem: .python,
            languages: ["python"],
            manifests: ["pyproject.toml"],
            localServers: [[".venv/bin/pyright-langserver", "--stdio"], [".venv/bin/pylsp"]]),
    ]

    static let manifestNames: Set<String> = Set(all.flatMap(\.manifests))
}

/// Generic, data-driven workspace detector supporting Tinfold, Swift, Go, Rust, Node, and Python.
public enum WorkspaceDetector {
    private static let skippedDirs: Set<String> = [
        ".git", ".DS_Store", ".build", "build", "node_modules", "target", ".venv", ".worktrees",
    ]

    /// Whether a path points to a manifest file whose change may alter project routing.
    public static func isManifest(_ path: String) -> Bool {
        EcosystemProbe.manifestNames.contains(Paths.name(path))
    }

    /// Authoritative upward resolution from `filePath` to `workspaceRoot` (no depth cap).
    /// Resolves `projectRoot` and repo-local toolchain independently so nested sub-projects
    /// (such as `tools/tinstudy/server`) keep their own manifest root while finding the repo toolchain.
    public static func resolveProject(
        for filePath: String, in workspaceRoot: String, language: String
    ) -> ResolvedProject? {
        guard let probe = EcosystemProbe.all.first(where: { $0.languages.contains(language) }) else { return nil }
        guard Paths.contains(workspaceRoot, filePath) else { return nil }
        let fm = FileManager.default
        let startDir = isDirectory(filePath, fm) ? filePath : Paths.parent(filePath)

        // 1. Walk upward to find the nearest project manifest.
        var projectRoot: String?
        var dir = startDir
        while Paths.contains(workspaceRoot, dir) {
            if matchesManifest(probe, in: dir, fm: fm) {
                projectRoot = dir
                break
            }
            if dir == workspaceRoot || dir == "/" { break }
            dir = Paths.parent(dir)
        }
        let resolvedRoot = projectRoot ?? workspaceRoot

        // 2. Independently walk upward from projectRoot to workspaceRoot for repo-local toolchain/libraries.
        var localExe: String?
        var localArgs: [String] = []
        var toolchainHome: String?
        dir = resolvedRoot
        while Paths.contains(workspaceRoot, dir) {
            if localExe == nil {
                for command in probe.localServers {
                    let candidate = Paths.join(dir, command[0])
                    if isExecutableFile(candidate, fm) {
                        localExe = Paths.canonical(candidate) ?? candidate
                        localArgs = Array(command.dropFirst())
                        break
                    }
                }
            }
            if probe.ecosystem == .tinfold, toolchainHome == nil, isToolchainHome(dir, fm) {
                toolchainHome = dir
            }
            if dir == workspaceRoot || dir == "/" { break }
            dir = Paths.parent(dir)
        }

        // Only emit inferred options when Tinfold found a home not beside a toolchain binary.
        var inferredOptions: String?
        if probe.ecosystem == .tinfold, let home = toolchainHome {
            let besideBinary = localExe.map { Paths.parent(Paths.parent($0)) == home } ?? false
            if !besideBinary,
                let data = try? JSONSerialization.data(
                    withJSONObject: ["home": home], options: [.sortedKeys, .withoutEscapingSlashes])
            {
                inferredOptions = String(decoding: data, as: UTF8.self)
            }
        }

        guard projectRoot != nil || localExe != nil || inferredOptions != nil else { return nil }
        return ResolvedProject(
            workspaceRoot: workspaceRoot,
            projectRoot: resolvedRoot,
            ecosystem: probe.ecosystem,
            toolchainExecutable: localExe,
            toolchainArguments: localArgs,
            inferredOptions: inferredOptions)
    }

    /// Bounded, cancellable background discovery of components (compiler, libs, tools, packages) for the toolbar switcher.
    public static func discoverComponents(
        in roots: [String], showsIgnored: Bool = false, maxDepth: Int = 4
    ) -> [WorkspaceComponent] {
        var components: [WorkspaceComponent] = []
        var seen: Set<String> = []
        let fm = FileManager.default

        func add(_ component: WorkspaceComponent) {
            if seen.insert(component.path).inserted { components.append(component) }
        }

        for root in roots {
            if Task.isCancelled { return [] }
            let ignore = showsIgnored ? nil : Ignore(root: root)

            // Tinfold repo-level components (compiler, std, deps in tinfold.json, tools/*).
            if matchesManifest(EcosystemProbe.all[0], in: root, fm: fm) {
                discoverTinfoldRoot(root: root, fm: fm, add: add)
            }

            // Generic bounded walk for nested manifests (Swift, Go, Rust, Node, Python, nested Tinfold).
            var stack: [(folder: String, depth: Int)] = [(root, 0)]
            while let (folder, depth) = stack.popLast() {
                if Task.isCancelled { return [] }
                if folder != root {
                    for probe in EcosystemProbe.all where matchesManifest(probe, in: folder, fm: fm) {
                        let rel = relativePath(folder, from: root)
                        let kind: WorkspaceComponent.Kind =
                            rel.hasPrefix("tools/") ? .tool : rel.hasPrefix("libs/") ? .library : .package
                        add(WorkspaceComponent(
                            name: Paths.name(folder), path: folder, relativePath: rel,
                            workspaceRoot: root, ecosystem: probe.ecosystem, kind: kind))
                    }
                }
                guard depth < maxDepth else { continue }
                guard let names = try? fm.contentsOfDirectory(atPath: folder) else { continue }
                for name in names.sorted() {
                    if skippedDirs.contains(name) { continue }
                    let child = Paths.join(folder, name)
                    guard isRealDirectory(child) else { continue }
                    if let ignore, ignore.excludes(child, isFolder: true) { continue }
                    stack.append((child, depth + 1))
                }
            }
        }

        return components.sorted { a, b in
            if a.workspaceRoot != b.workspaceRoot { return a.workspaceRoot < b.workspaceRoot }
            return a.relativePath.localizedStandardCompare(b.relativePath) == .orderedAscending
        }
    }

    private static func discoverTinfoldRoot(
        root: String, fm: FileManager, add: (WorkspaceComponent) -> Void
    ) {
        let compilerDir = Paths.join(root, "compiler")
        if isDirectory(compilerDir, fm) {
            add(WorkspaceComponent(
                name: "compiler", path: compilerDir, relativePath: "compiler",
                workspaceRoot: root, ecosystem: .tinfold, kind: .compiler))
        }
        let stdDir = Paths.join(root, "std")
        if isDirectory(stdDir, fm) {
            add(WorkspaceComponent(
                name: "std", path: stdDir, relativePath: "std",
                workspaceRoot: root, ecosystem: .tinfold, kind: .library))
        }
        // Parse `deps` from tinfold.json (e.g. libs/ml, libs/data, libs/firebase).
        let manifest = Paths.join(root, "tinfold.json")
        if let data = fm.contents(atPath: manifest),
            let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            let deps = json["deps"] as? [String: [String: Any]]
        {
            for (depName, entry) in deps.sorted(by: { $0.key < $1.key }) {
                guard let rel = entry["path"] as? String else { continue }
                let resolved = URL(
                    fileURLWithPath: rel, relativeTo: URL(fileURLWithPath: root, isDirectory: true)
                ).standardizedFileURL.path
                let canonical = Paths.canonical(resolved) ?? resolved
                guard Paths.contains(root, canonical), isDirectory(canonical, fm) else { continue }
                add(WorkspaceComponent(
                    name: depName, path: canonical, relativePath: relativePath(canonical, from: root),
                    workspaceRoot: root, ecosystem: .tinfold, kind: .library))
            }
        }
    }

    /// Resolves how to run a project. Returns nil when no unambiguous entry point (like `main.tin`) exists.
    public static func resolveRunTarget(
        in projectRoot: String, workspaceRoot: String, activeFile: String?, folders: [String]
    ) -> RunTarget? {
        let fm = FileManager.default
        let inProjectActive = activeFile.flatMap { Paths.contains(projectRoot, $0) ? $0 : nil }

        // 1. Tinfold project or active .tin file inside this project
        if inProjectActive?.hasSuffix(".tin") == true || matchesManifest(EcosystemProbe.all[0], in: projectRoot, fm: fm) {
            guard let compiler = findTinfoldCompiler(from: projectRoot, workspaceRoot: workspaceRoot, folders: folders, fm: fm)
            else { return nil }
            let entry: String?
            if let inProjectActive, Paths.name(inProjectActive) == "main.tin" {
                entry = inProjectActive
            } else if fm.fileExists(atPath: Paths.join(projectRoot, "main.tin")) {
                entry = Paths.join(projectRoot, "main.tin")
            } else if fm.fileExists(atPath: Paths.join(projectRoot, "src/main.tin")) {
                entry = Paths.join(projectRoot, "src/main.tin")
            } else {
                entry = nil
            }
            guard let entry else { return nil }
            return RunTarget(
                program: compiler,
                arguments: ["run", entry],
                workingDirectory: projectRoot,
                projectRoot: projectRoot,
                ecosystem: .tinfold,
                title: Paths.name(entry))
        }

        // 2. Swift package
        if fm.fileExists(atPath: Paths.join(projectRoot, "Package.swift")),
            let swift = findInFolders("swift", folders: folders, fm: fm)
        {
            return RunTarget(
                program: swift, arguments: ["run"], workingDirectory: projectRoot,
                projectRoot: projectRoot, ecosystem: .swift, title: Paths.name(projectRoot))
        }

        // 3. Go module
        if fm.fileExists(atPath: Paths.join(projectRoot, "go.mod"))
            || fm.fileExists(atPath: Paths.join(projectRoot, "go.work")),
            let go = findInFolders("go", folders: folders, fm: fm)
        {
            return RunTarget(
                program: go, arguments: ["run", "."], workingDirectory: projectRoot,
                projectRoot: projectRoot, ecosystem: .go, title: Paths.name(projectRoot))
        }

        // 4. Rust crate
        if fm.fileExists(atPath: Paths.join(projectRoot, "Cargo.toml")),
            let cargo = findInFolders("cargo", folders: folders, fm: fm)
        {
            return RunTarget(
                program: cargo, arguments: ["run"], workingDirectory: projectRoot,
                projectRoot: projectRoot, ecosystem: .rust, title: Paths.name(projectRoot))
        }

        // 5. Node package with `scripts.start`
        let pkgPath = Paths.join(projectRoot, "package.json")
        if let data = fm.contents(atPath: pkgPath),
            let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            let scripts = json["scripts"] as? [String: Any],
            scripts["start"] is String,
            let npm = findInFolders("npm", folders: folders, fm: fm)
        {
            return RunTarget(
                program: npm, arguments: ["start"], workingDirectory: projectRoot,
                projectRoot: projectRoot, ecosystem: .node, title: Paths.name(projectRoot))
        }

        return nil
    }

    /// Checks whether Tinfold source text defines a `main` function, skipping comments and string literals.
    public static func hasMainFunction(in text: String) -> Bool {
        let bytes = Array(text.utf8)
        let n = bytes.count
        var i = 0
        var blockDepth = 0
        func isIdent(_ b: UInt8) -> Bool {
            (b >= 0x61 && b <= 0x7A) || (b >= 0x41 && b <= 0x5A) || (b >= 0x30 && b <= 0x39) || b == 0x5F
        }
        func isSpace(_ b: UInt8) -> Bool { b == 0x20 || b == 0x09 || b == 0x0D || b == 0x0A }
        while i < n {
            if blockDepth > 0 {
                if i + 1 < n, bytes[i] == 0x2F, bytes[i + 1] == 0x2A { blockDepth += 1; i += 2 }
                else if i + 1 < n, bytes[i] == 0x2A, bytes[i + 1] == 0x2F { blockDepth -= 1; i += 2 }
                else { i += 1 }
                continue
            }
            if i + 1 < n, bytes[i] == 0x2F, bytes[i + 1] == 0x2F {
                i += 2
                while i < n, bytes[i] != 0x0A { i += 1 }
                continue
            }
            if i + 1 < n, bytes[i] == 0x2F, bytes[i + 1] == 0x2A {
                blockDepth = 1
                i += 2
                continue
            }
            if bytes[i] == 0x22 {  // '"'
                i += 1
                while i < n {
                    if bytes[i] == 0x5C { i += 2; continue }
                    if bytes[i] == 0x22 { i += 1; break }
                    i += 1
                }
                continue
            }
            // Match `fun` keyword followed by whitespace, `main`, optional whitespace, and `(`.
            if i + 3 <= n, bytes[i] == 0x66, bytes[i + 1] == 0x75, bytes[i + 2] == 0x6E,
                (i == 0 || !isIdent(bytes[i - 1])),
                (i + 3 < n && isSpace(bytes[i + 3]))
            {
                var j = i + 3
                while j < n, isSpace(bytes[j]) { j += 1 }
                if j + 4 <= n, bytes[j] == 0x6D, bytes[j + 1] == 0x61, bytes[j + 2] == 0x69, bytes[j + 3] == 0x6E,
                    (j + 4 == n || !isIdent(bytes[j + 4]))
                {
                    var k = j + 4
                    while k < n, isSpace(bytes[k]) { k += 1 }
                    if k < n, bytes[k] == 0x28 { return true }  // '('
                }
            }
            i += 1
        }
        return false
    }

    /// Resolves a RunTarget for the currently open file: runs it directly if it defines `main`,
    /// otherwise falls back to `main.tin` in the same directory.
    public static func resolveRunCurrentTarget(
        filePath: String, text: String, projectRoot: String, workspaceRoot: String, folders: [String]
    ) -> RunTarget? {
        let fm = FileManager.default
        let dir = Paths.parent(filePath)
        if filePath.hasSuffix(".tin") {
            guard let compiler = findTinfoldCompiler(from: dir, workspaceRoot: workspaceRoot, folders: folders, fm: fm)
            else { return nil }
            let entry: String?
            if hasMainFunction(in: text) {
                entry = filePath
            } else {
                let siblingMain = Paths.join(dir, "main.tin")
                entry = fm.fileExists(atPath: siblingMain) ? siblingMain : nil
            }
            guard let entry else { return nil }
            return RunTarget(
                program: compiler,
                arguments: ["run", entry],
                workingDirectory: dir,
                projectRoot: projectRoot,
                ecosystem: .tinfold,
                title: Paths.name(entry))
        }
        return resolveRunTarget(in: projectRoot, workspaceRoot: workspaceRoot, activeFile: filePath, folders: folders)
    }

    /// Finds the Tinfold compiler binary walking upward from `projectRoot` to `workspaceRoot`, then `$PATH`, then `~/.tinfold/bin`.
    public static func findTinfoldCompiler(
        from projectRoot: String, workspaceRoot: String, folders: [String], fm: FileManager = .default
    ) -> String? {
        var dir = projectRoot
        while Paths.contains(workspaceRoot, dir) {
            for rel in ["build/tinfold", "build/stage2/tinfold", "build/stage1/tinfold"] {
                let candidate = Paths.join(dir, rel)
                if isExecutableFile(candidate, fm) { return Paths.canonical(candidate) ?? candidate }
            }
            if dir == workspaceRoot || dir == "/" { break }
            dir = Paths.parent(dir)
        }
        if let global = findInFolders("tinfold", folders: folders, fm: fm) { return global }
        let home = ("~/.tinfold/bin/tinfold" as NSString).expandingTildeInPath
        return isExecutableFile(home, fm) ? (Paths.canonical(home) ?? home) : nil
    }

    private static func findInFolders(_ name: String, folders: [String], fm: FileManager) -> String? {
        for folder in folders {
            let candidate = Paths.join(folder, name)
            if isExecutableFile(candidate, fm) { return candidate }
        }
        return nil
    }

    private static func isToolchainHome(_ folder: String, _ fm: FileManager) -> Bool {
        fm.fileExists(atPath: Paths.join(folder, "std/drop.tin"))
            && fm.fileExists(atPath: Paths.join(folder, "runtime/tinfold-rt.c"))
    }

    private static func matchesManifest(_ probe: EcosystemProbe, in folder: String, fm: FileManager) -> Bool {
        if probe.manifests.contains(where: { fm.fileExists(atPath: Paths.join(folder, $0)) }) { return true }
        if probe.ecosystem == .tinfold {
            return isDirectory(Paths.join(folder, "compiler"), fm) && isToolchainHome(folder, fm)
        }
        return false
    }

    private static func relativePath(_ path: String, from root: String) -> String {
        guard path != root, Paths.contains(root, path) else { return Paths.name(path) }
        return String(path.dropFirst(root.count + 1))
    }

    private static func isDirectory(_ path: String, _ fm: FileManager) -> Bool {
        var isDir: ObjCBool = false
        return fm.fileExists(atPath: path, isDirectory: &isDir) && isDir.boolValue
    }

    private static func isRealDirectory(_ path: String) -> Bool {
        var st = stat()
        return lstat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
    }

    private static func isExecutableFile(_ path: String, _ fm: FileManager) -> Bool {
        var isDir: ObjCBool = false
        return fm.isExecutableFile(atPath: path) && fm.fileExists(atPath: path, isDirectory: &isDir) && !isDir.boolValue
    }
}
