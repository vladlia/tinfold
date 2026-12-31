import Foundation
import Testing

@testable import TinCodeCore

@Suite struct WorkspaceDetectorTests {
    @MainActor @Test func resolvesNestedTinfoldProjectWithRepoToolchainAndLibraryRoot() throws {
        let project = try Project([
            "tinfold.json": "{\"deps\": {\"ml\": {\"path\": \"libs/ml\"}}}",
            "compiler/src/main.tin": "fun main() {}",
            "std/drop.tin": "",
            "runtime/tinfold-rt.c": "",
            "libs/ml/tensor.tin": "",
            "tools/tinstudy/server/tinfold.json": "{\"source_root\": \"src\"}",
            "tools/tinstudy/server/src/main.tin": "fun main() {}",
            "tools/tincode/src/macos/Package.swift": "// swift-tools-version: 6.0",
            "tools/tincode/src/macos/Sources/App.swift": "",
            "build/lsp/tinfold-lsp": "#!/bin/sh\nexit 0\n",
        ])
        chmod(project.path("build/lsp/tinfold-lsp"), 0o755)

        // Nested Tinfold project uses its own manifest root while finding the repo's toolchain home.
        let nested = try #require(WorkspaceDetector.resolveProject(
            for: project.path("tools/tinstudy/server/src/main.tin"),
            in: project.folder, language: "tinfold"))
        #expect(nested.projectRoot == project.path("tools/tinstudy/server"))
        #expect(nested.toolchainExecutable == project.path("build/lsp/tinfold-lsp"))
        #expect(nested.inferredOptions?.contains(project.folder) == true)

        // Nested Swift package gets its own Package.swift root.
        let swiftPkg = try #require(WorkspaceDetector.resolveProject(
            for: project.path("tools/tincode/src/macos/Sources/App.swift"),
            in: project.folder, language: "swift"))
        #expect(swiftPkg.projectRoot == project.path("tools/tincode/src/macos"))
        #expect(swiftPkg.ecosystem == .swift)

        // Component discovery finds compiler, std, deps (ml), nested Tinfold server, and Swift package.
        let components = WorkspaceDetector.discoverComponents(in: [project.folder])
        let rels = Set(components.map(\.relativePath))
        #expect(rels.contains("compiler"))
        #expect(rels.contains("std"))
        #expect(rels.contains("libs/ml"))
        #expect(rels.contains("tools/tinstudy/server"))
        #expect(rels.contains("tools/tincode/src/macos"))
    }

    @MainActor @Test func detectedExecutableAndOptionsRequireTrustRegardlessOfAbsolutePath() throws {
        let detected = ResolvedProject(
            workspaceRoot: "/repo",
            projectRoot: "/repo/sub",
            ecosystem: .tinfold,
            toolchainExecutable: "/repo/build/lsp/tinfold-lsp",
            inferredOptions: "{\"home\":\"/repo\"}")
        let table = LanguageTable()
        let candidates = table.servers(for: "tinfold", detected: detected)
        let first = try #require(candidates.first)
        #expect(first.provenance == .detectedExecutable)
        #expect(first.needsTrust)
        let withOptions = try #require(candidates.first { $0.provenance == .detectedOptions })
        #expect(withOptions.needsTrust)
    }

    @MainActor @Test func runTargetDetectsMainTinOrReturnsNilWhenMissing() throws {
        let withMain = try Project([
            "tinfold.json": "{}",
            "src/main.tin": "fun main() {}",
            "build/stage2/tinfold": "#!/bin/sh\necho hi\n",
        ])
        chmod(withMain.path("build/stage2/tinfold"), 0o755)
        let target = try #require(WorkspaceDetector.resolveRunTarget(
            in: withMain.folder, workspaceRoot: withMain.folder, activeFile: nil, folders: []))
        #expect(target.program == withMain.path("build/stage2/tinfold"))
        #expect(target.arguments == ["run", withMain.path("src/main.tin")])

        let withoutMain = try Project([
            "tinfold.json": "{}",
            "src/helper.tin": "fun helper() {}",
            "build/stage2/tinfold": "#!/bin/sh\necho hi\n",
        ])
        chmod(withoutMain.path("build/stage2/tinfold"), 0o755)
        #expect(WorkspaceDetector.resolveRunTarget(
            in: withoutMain.folder, workspaceRoot: withoutMain.folder,
            activeFile: withoutMain.path("src/helper.tin"), folders: []) == nil)
    }

    @MainActor @Test func runTrustIsIndependentFromLspTrust() throws {
        let folder = FileManager.default.temporaryDirectory.appendingPathComponent("tincode-trust-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: folder) }
        let support = LanguageSupport(folder: folder, folders: [])
        let launch = Launch(program: "/usr/bin/true", arguments: [], options: "/repo")
        support.remember(true, launch, in: "/repo", for: .languageServer)
        #expect(support.isAllowed(launch, in: "/repo", for: .languageServer) == true)
        #expect(support.isAllowed(launch, in: "/repo", for: .runProgram) == nil)
        support.remember(false, launch, in: "/repo", for: .runProgram)
        #expect(support.isAllowed(launch, in: "/repo", for: .runProgram) == false)
        #expect(support.isAllowed(launch, in: "/repo", for: .languageServer) == true)
    }

    @MainActor @Test func programRunnerStreamsAndStopsCleanly() async throws {
        let runner = ProgramRunner()
        let target = RunTarget(
            program: "/bin/echo", arguments: ["hello-tincode"], workingDirectory: "/tmp",
            projectRoot: "/tmp", title: "echo")
        runner.start(target, folders: ["/bin", "/usr/bin"])
        try await wait("runner finishes") { runner.state == .exited(0) }
        #expect(runner.output.trimmingCharacters(in: .whitespacesAndNewlines) == "hello-tincode")
    }

    @Test func utf8ChunkDecoderHandlesNonZeroStartIndexAndSplitScalars() {
        var data = Data(repeating: 0x41, count: 1000)
        // First decode removes 1000 bytes, leaving Foundation Data with startIndex == 1000.
        let first = ProgramRunner.decodeCompleteUTF8(&data)
        #expect(first?.count == 1000)
        // Append first 2 bytes of 4-byte emoji 🦊 (F0 9F A6 8A).
        data.append(contentsOf: [0x61, 0xF0, 0x9F])
        let second = ProgramRunner.decodeCompleteUTF8(&data)
        #expect(second == "a")
        #expect(data.count == 2)
        // Complete the emoji.
        data.append(contentsOf: [0xA6, 0x8A])
        let third = ProgramRunner.decodeCompleteUTF8(&data)
        #expect(third == "🦊")
        #expect(data.isEmpty)
    }

    @MainActor @Test func selectedSwiftComponentIgnoresUnrelatedTinTab() throws {
        let project = try Project([
            "tinfold.json": "{}",
            "compiler/src/main.tin": "fun main() {}",
            "tools/app/Package.swift": "// swift-tools-version: 6.0",
        ])
        let target = WorkspaceDetector.resolveRunTarget(
            in: project.path("tools/app"), workspaceRoot: project.folder,
            activeFile: project.path("compiler/src/main.tin"), folders: ["/usr/bin"])
        #expect(target?.ecosystem == .swift)
    }

    @MainActor @Test func runCurrentRunsOpenMainOrFallsBackToDirectoryMainTin() throws {
        let project = try Project([
            "build/tinfold": "#!/bin/sh\necho ok\n",
            "pkg/main.tin": "fun main() {}",
            "pkg/helper.tin": "fun helper() {}",
            "solo/app.tin": "fun main() {}",
            "empty/util.tin": "fun util() {}",
        ])
        chmod(project.path("build/tinfold"), 0o755)

        // Open file defines main -> runs that file directly.
        let direct = try #require(WorkspaceDetector.resolveRunCurrentTarget(
            filePath: project.path("solo/app.tin"), text: "fun main() {}",
            projectRoot: project.folder, workspaceRoot: project.folder, folders: []))
        #expect(direct.arguments == ["run", project.path("solo/app.tin")])

        // Open file has no main -> falls back to main.tin in the same directory.
        let fallback = try #require(WorkspaceDetector.resolveRunCurrentTarget(
            filePath: project.path("pkg/helper.tin"), text: "fun helper() {}",
            projectRoot: project.folder, workspaceRoot: project.folder, folders: []))
        #expect(fallback.arguments == ["run", project.path("pkg/main.tin")])

        // Neither file nor directory has main.tin -> returns nil.
        #expect(WorkspaceDetector.resolveRunCurrentTarget(
            filePath: project.path("empty/util.tin"), text: "fun util() {}",
            projectRoot: project.folder, workspaceRoot: project.folder, folders: []) == nil)

        // Block-commented `fun main()` is ignored; tabbed/multi-space `fun\tmain ()` is detected.
        #expect(!WorkspaceDetector.hasMainFunction(in: "/*\nfun main() {}\n*/\nfun helper() {}"))
        #expect(!WorkspaceDetector.hasMainFunction(in: "let s = \"fun main() {}\""))
        #expect(WorkspaceDetector.hasMainFunction(in: "pub\tfun   main\t() {}"))
    }
}
