import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

@MainActor struct LanguageTableTests {
    @Test func laterLayersWinForEachValue() throws {
        let user = try LanguageTable.entries(
            ["rust": ["command": ["mine"]], "zig": ["extensions": ["zig"], "command": ["zls"]]], in: "u")
        let table = LanguageTable(
            user: user,
            workspace: try LanguageTable.entries(
                [
                    "rust": ["initializationOptions": ["b": 1, "a": 2]], "python": ["extensions": ["bzl", "PY"]],
                ], in: "w"))
        #expect(["a.rs", "a.zig", "x/a.bzl", "a.py", "a.pyi", "Dockerfile"].map(table.language) == [
            "rust", "zig", "python", "python", "plaintext", "dockerfile",
        ])
        let servers = table.servers(for: "rust")
        #expect(servers.map(\.command) == [["mine"], ["rust-analyzer"], ["mine"], ["rust-analyzer"]])
        #expect(servers.map(\.isFromWorkspace) == [true, true, false, false])
        #expect(servers.first?.options == #"{"a":2,"b":1}"#)
        // Endings alone run no program.
        #expect(table.servers(for: "python").allSatisfy { !$0.needsTrust })
    }

    @Test(arguments: [
        "[", #"{"rust": 1}"#, #"{"rust": {"command": "x"}}"#, #"{"rust": {"command": []}}"#,
        #"{"rust": {"extensions": [1]}}"#,
    ])
    func aBrokenFileSaysWhatIsWrong(text: String) throws {
        let project = try Project(["languages.json": text])
        #expect(throws: Problem.self) { try LanguageTable.read(project.path("languages.json")) }
    }

    @Test func aProgramNamedByItsPlaceInTheRootNeedsTrust() throws {
        let project = try Project(["build/lsp/tinfold-lsp": "", "bin/tinfold-lsp": ""])
        let all = LanguageTable().servers(for: "tinfold"), folders = [project.path("bin")]
        // The last one is the user's own, in the home folder.
        let servers = all.prefix(2)
        #expect(all.count == 3 && !all[2].needsTrust)
        #expect(servers.allSatisfy { $0.launch(in: project.folder, folders) == nil }, "Nobody can run them")
        for name in ["build/lsp/tinfold-lsp", "bin/tinfold-lsp"] { chmod(project.path(name), 0o755) }
        #expect(servers.map { $0.launch(in: project.folder, folders)?.program } == [
            project.path("build/lsp/tinfold-lsp"), project.path("bin/tinfold-lsp"),
        ])
        #expect(servers.map(\.needsTrust) == [true, false])
    }

    @Test func messagesComeInAnyPieces() throws {
        let text = "Content-Length: 9\r\nX: y\r\n\r\n{\"a\":\"é\"}content-length:2\r\n\r\n{}"
        // é has two bytes.
        let data = Data(text.replacingOccurrences(of: "Length: 9", with: "Length: 10").utf8)
        for size in 1...data.count {
            var reader = MessageReader(), found: [Message] = []
            for start in stride(from: 0, to: data.count, by: size) {
                found += try reader.read(data[start..<min(start + size, data.count)])
            }
            #expect(found.count == 2 && found.first?.body["a"] as? String == "é")
        }
        var reader = MessageReader()
        #expect(throws: Problem.self) { try reader.read(Data("Usage: tool\r\n\r\n".utf8)) }
    }

    @Test func theShellTellsItsPath() throws {
        let project = try Project([
            "noisy": "#!/bin/sh\necho Welcome\nsleep 3 &\nshift\nPATH=/one:/two exec /bin/sh -c \"$1\"\n",
            "stuck": "#!/bin/sh\nsleep 3 &\nexec sleep 60\n",
        ])
        for name in ["noisy", "stuck"] { chmod(project.path(name), 0o755) }
        // Both leave a program behind that keeps the output open.
        let clock = ContinuousClock.now
        #expect(LoginShell.ask(project.path("noisy")) == "/one:/two")
        #expect(LoginShell.ask(project.path("stuck"), limit: 0.2) == nil)
        #expect(ContinuousClock.now - clock < .seconds(2))
    }
}

@MainActor struct ServerTests {
    /// The server answers a hover with its own copy of the text.
    @Test(arguments: [1, 2]) func theServerHasTheSameText(sync: Int) async throws {
        let trial = try Trial(["a.rs": "é😀 one\ntwo\nthree"], ["capabilities": ["textDocumentSync": sync]])
        let (file, server) = try await trial.open()
        let edits: [[[Any]]] = [
            [[4, 5, "O", [0, 4, 0, 5]], [8, 11, "2\n2", [1, 0, 1, 3]]],
            [[0, 0, "x", [0, 0, 0, 0]]],
        ]
        for edit in edits {
            let edit = try #require(TextBuffer.Edit(["version": file.buffer.version, "edits": edit]))
            #expect(file.buffer.apply(edit))
        }
        #expect(await server.hover(in: file, at: start)?.contents == "xé😀 One\n2\n2\nthree")
        #expect(trial.messages("textDocument/didChange").count == (sync == 1 ? 1 : 2))
        // A new text without an editor, as after a change on disk.
        try trial.project.write("a.rs", "new")
        await file.checkDisk()
        #expect(await server.hover(in: file, at: start)?.contents == "new")
        await trial.end()
    }

    @Test func theServerFollowsTheTabs() async throws {
        let trial = try Trial(["a.rs": "bad", "b.rs": "fine", "c.txt": ""])
        let (file, server) = try await trial.open()
        try await wait("the report") { trial.workspace.languages.report(on: file)?.diagnostics.first?.code == "E1" }
        trial.workspace.type("x", in: file)
        try file.save()
        let other = try await trial.workspace.file(trial.project.path("b.rs"))
        #expect(trial.workspace.languages.server(of: other) === server)
        try trial.workspace.rename(other.path, to: "d.rs")
        await trial.workspace.close(file) { _ in .discard }
        try trial.project.write("e.rs", "")
        try await wait("all messages") {
            trial.messages("textDocument/didClose").count == 2
                && !trial.messages("workspace/didChangeWatchedFiles").isEmpty
        }
        #expect(trial.messages("textDocument/didOpen").count == 3)
        #expect(trial.messages("textDocument/didSave").first?["text"] as? String == "xbad")
        let text = try await trial.workspace.file(trial.project.path("c.txt"))
        try await wait("the answer that a plain text has no server") {
            if case .unavailable = trial.workspace.languages.status(of: text) { true } else { false }
        }
        await trial.end()
    }

    @Test func aCrashedServerGetsTheFilesAgain() async throws {
        let trial = try Trial(["a.rs": "one"], ["crash": "textDocument/hover"])
        let (file, server) = try await trial.open()
        for count in 2...3 {
            trial.workspace.type("x", in: file)
            #expect(await server.hover(in: file, at: start) == nil)
            if count == 3 { break }
            try await wait("a new process") {
                trial.messages("textDocument/didOpen").count == count && server.state == .ready
            }
        }
        let opened = trial.messages("textDocument/didOpen").last?["textDocument"] as? [String: Any]
        #expect(opened?["text"] as? String == "xone")
        // The second crash still starts it again, and the third doesn't.
        try await wait("the third process") { trial.processes.count == 3 && server.state == .ready }
        #expect(await server.hover(in: file, at: start) == nil)
        #expect(server.state == .failed("The server ended three times in a minute."))
        #expect(server.log.contains("Hello") && server.log.contains("code 3"))
        trial.workspace.languages.restart(for: file)
        try await wait("a restart") { trial.workspace.languages.server(of: file)?.state == .ready }
        #expect(trial.processes.count == 4)
        await trial.end()
    }

    @Test func aProgramThatIsNoServerFails() async throws {
        for command in [["/bin/echo", "x"], ["/usr/bin/false"]] {
            let trial = try Trial()
            try trial.configure(["rust": ["command": command]])
            trial.start()
            let file = try await trial.workspace.file(trial.project.path("a.rs"))
            try await wait("the failure") {
                if case .failed? = trial.workspace.languages.server(of: file)?.state { true } else { false }
            }
            await trial.end()
        }
    }

    @Test func aServerThatNeverStartsFails() async throws {
        let trial = try Trial(["a.rs": "one"], ["hang": ["initialize"]])
        trial.workspace.languages.timing.start = .milliseconds(300)
        trial.start()
        let file = try await trial.workspace.file(trial.project.path("a.rs"))
        try await wait("the failure") {
            if case .failed? = trial.workspace.languages.server(of: file)?.state { true } else { false }
        }
        #expect(trial.processes.count == 3)
        await trial.end()
    }

    @Test func aServerThatStopsReadingIsReplaced() async throws {
        let trial = try Trial(
            ["a.rs": "one"], ["stall": "textDocument/didSave", "capabilities": ["textDocumentSync": 1]])
        trial.workspace.languages.timing.write = 0.3
        let (file, _) = try await trial.open()
        // More than a pipe holds.
        trial.workspace.type(String(repeating: "x", count: 1 << 17), in: file)
        try file.save()
        trial.workspace.type("y", in: file)
        try await wait("another process") { trial.processes.count > 1 }
        await trial.end()
    }

    @Test func anEditEndsTheWaitForAnAnswer() async throws {
        let trial = try Trial(["a.rs": "one"], ["hang": ["textDocument/formatting"]])
        let (file, _) = try await trial.open()
        let formatting = Task { try await trial.workspace.format(file) }
        try await wait("the question") { !trial.messages("textDocument/formatting").isEmpty }
        trial.workspace.type("x", in: file)
        await #expect(throws: Problem.self) { try await formatting.value }
        await trial.end()
    }

    @Test func aLibraryFileKeepsTheServerThatLedToIt() async throws {
        let library = try Project(["vector": "bad"]), path = library.path("vector")
        let trial = try Trial(["a.rs": "one"], ["library": Paths.uri(path)])
        let (_, server) = try await trial.open()
        try await wait("the report") { server.reports[path]?.diagnostics.count == 1 }
        try await trial.workspace.open(path, from: server)
        let file = try #require(trial.workspace.selected)
        try await wait("the server") { trial.workspace.languages.server(of: file) === server }
        #expect(await server.hover(in: file, at: start)?.contents == "bad")
        await trial.end()
    }

    @Test func lateAnswersDontCount() async throws {
        let trial = try Trial(["a.rs": "one"], ["delay": ["textDocument/hover": 0.2]])
        let (file, server) = try await trial.open()
        async let late = server.hover(in: file, at: start)
        try await wait("the question") { !trial.messages("textDocument/hover").isEmpty }
        trial.workspace.type("x", in: file)
        #expect(await late == nil)
        #expect(await server.hover(in: file, at: start)?.contents == "xone")
        // The file gets another name while the server thinks.
        let old = trial.messages("textDocument/hover").count
        async let renamed = server.hover(in: file, at: start)
        try await wait("the question") { trial.messages("textDocument/hover").count == old + 1 }
        try trial.workspace.rename(file.path, to: "b.rs")
        #expect(await renamed == nil)
        let abandoned = Task { await server.hover(in: file, at: start) }
        try await wait("the question") { trial.messages("textDocument/hover").count == old + 2 }
        abandoned.cancel()
        #expect(await abandoned.value == nil)
        try await wait("the cancellation") { trial.messages("$/cancelRequest").count == 3 }
        await trial.end()
    }

    @Test func reportsAboutOldTextDontCount() async throws {
        let trial = try Trial(["a.rs": "bad"], ["capabilities": ["textDocumentSync": ["openClose": true, "change": 0]]])
        let (file, server) = try await trial.open()
        try await wait("the report") { server.reports[file.path]?.diagnostics.count == 1 }
        #expect(await server.hover(in: file, at: start)?.contents == "bad")
        await trial.end()
    }

    @Test func aServerIsAskedOnlyWhatItCan() async throws {
        let none = [
            "hoverProvider": false, "completionProvider": false, "signatureHelpProvider": false,
            "documentFormattingProvider": false, "textDocumentSync": ["openClose": false, "change": 0],
        ] as [String: Any]
        let trial = try Trial(["a.rs": "a  b"], ["capabilities": none])
        let (file, server) = try await trial.open()
        #expect(await server.hover(in: file, at: start) == nil)
        #expect(await server.completions(in: file, at: start, trigger: nil).items.isEmpty)
        #expect(await server.signature(in: file, at: start) == nil)
        await #expect(throws: Problem.self) { try await trial.workspace.format(file) }
        #expect(trial.messages("textDocument/didOpen").isEmpty, "It didn't ask for the open files")
        #expect(trial.messages("textDocument/hover").isEmpty && trial.messages("textDocument/formatting").isEmpty)
        await trial.end()
    }

    @Test(arguments: ["shutdown", "exit"]) func aServerThatHangsIsStopped(method: String) async throws {
        let trial = try Trial(["a.rs": "one"], ["hang": [method, "exit"]])
        _ = try await trial.open()
        let process = try #require(trial.processes.first), clock = ContinuousClock.now
        await trial.end()
        #expect(ContinuousClock.now - clock < .seconds(4))
        try await wait("the end of the process") { kill(process, 0) == -1 }
        #expect(!trial.messages("shutdown").isEmpty)
    }

    @Test func aRestartUsesTheNewSettings() async throws {
        let trial = try Trial(["a.zig": "one"])
        trial.start()
        let file = try await trial.workspace.file(trial.project.path("a.zig"))
        try await wait("no server") {
            if case .unavailable = trial.workspace.languages.status(of: file) { true } else { false }
        }
        try trial.configure(["zig": ["extensions": ["zig"], "command": try fakeServer([:])]])
        trial.workspace.languages.restart(for: file)
        try await wait("the server") { trial.workspace.languages.server(of: file)?.state == .ready }
        #expect(file.buffer.language == "zig")
        await trial.end()
    }

    @Test func languagesShareTheirServerInARoot() async throws {
        let trial = try Trial(["a.ts": "", "b.js": ""])
        let command = try fakeServer([:])
        try trial.configure(["typescript": ["command": command], "javascript": ["command": command]])
        let (file, server) = try await trial.open("a.ts")
        let (other, same) = try await trial.open("b.js")
        #expect(server === same && file !== other)
        try trial.workspace.removeRoot(trial.project.folder)
        #expect(trial.workspace.languages.servers.isEmpty)
        await trial.end()
    }
}

@MainActor struct TrustTests {
    /// A workspace file that names a server, beside the reader's own server.
    private func trial(_ marker: String = "one") throws -> Trial {
        let trial = try Trial(["a.rs": "one"])
        try setEntry(marker, trial)
        return trial
    }

    private func setEntry(_ marker: String, _ trial: Trial) throws {
        let entry = ["command": try fakeServer([:]), "initializationOptions": ["marker": marker]] as [String: Any]
        let json = try JSONSerialization.data(withJSONObject: ["folders": ["."], "languages": ["rust": entry]])
        try trial.project.write("p.tincode-workspace", json)
        if trial.workspace.file == nil {
            try trial.workspace.saveWorkspace(as: trial.project.path("p.tincode-workspace"))
            try trial.project.write("p.tincode-workspace", json)
        }
    }

    @Test func aRefusedServerIsPassedOverAndRemembered() async throws {
        let trial = try trial()
        trial.allows = false
        let (file, server) = try await trial.open()
        #expect(trial.asked.map(\.options) == [#"{"marker":"one"}"#])
        #expect(server.launch.options == nil && trial.processes.count == 1, "The reader's own server runs")
        // Another window doesn't ask again.
        #expect(trial.project.app.languages.isAllowed(trial.asked[0], in: trial.project.folder) == false)
        let next = LanguageSupport(folder: trial.project.stateFolder, folders: [])
        #expect(next.isAllowed(trial.asked[0], in: trial.project.folder) == false)
        #expect(next.isAllowed(trial.asked[0], in: "/elsewhere") == nil)
        // The reader changes their mind.
        trial.allows = true
        trial.workspace.languages.restart(for: file)
        try await wait("the other server") { trial.workspace.languages.server(of: file)?.launch.options != nil }
        #expect(trial.asked.count == 2)
        await trial.end()
    }

    @Test func otherOptionsAreAnotherQuestion() async throws {
        let trial = try trial()
        let (file, _) = try await trial.open()
        trial.workspace.languages.restart(for: file)
        try await wait("the restart") { trial.workspace.languages.server(of: file)?.state == .ready }
        #expect(trial.asked.count == 1, "The answer is known")
        try setEntry("two", trial)
        trial.workspace.languages.restart(for: file)
        try await wait("the question") { trial.asked.count == 2 }
        await trial.end()
    }

    @Test func nothingRunsWithoutAnAnswer() async throws {
        let trial = try Trial(["build/lsp/tinfold-lsp": "#!/bin/sh\n", "a.tin": ""])
        chmod(trial.project.path("build/lsp/tinfold-lsp"), 0o755)
        trial.allows = nil
        trial.start()
        let file = try await trial.workspace.file(trial.project.path("a.tin"))
        try await wait("the question") {
            if case .unavailable = trial.workspace.languages.status(of: file) { true } else { false }
        }
        #expect(trial.asked.map(\.program) == [trial.project.path("build/lsp/tinfold-lsp")])
        #expect(trial.workspace.languages.servers.isEmpty)
        #expect(trial.project.app.languages.isAllowed(trial.asked[0], in: trial.project.folder) == nil)
        await trial.end()
    }
}

/// The real server on the compiler's source. `tools/lsp/build.sh` builds it.
private let repository = (0..<7).reduce(URL(fileURLWithPath: #filePath)) { url, _ in
    url.deletingLastPathComponent()
}.path
private let realServer = repository + "/build/lsp/tinfold-lsp"

@MainActor @Test(.enabled(if: FileManager.default.isExecutableFile(atPath: realServer), "tools/lsp/build.sh builds it"))
func theRealServerKnowsTheCompiler() async throws {
    let project = try Project(["x": ""])
    let workspace = project.app.add()
    try workspace.addRoot(repository)
    workspace.languages.start { _, _ in true }
    let path = repository + "/compiler/src/main.tin"
    let file = try await workspace.file(path)
    try await wait("the server") { workspace.languages.server(of: file)?.state == .ready }
    let server = try #require(workspace.languages.server(of: file))
    #expect(server.launch.program == realServer)
    func hasErrors() -> Bool { server.reports[path]?.diagnostics.contains { $0.severity == .error } == true }
    let text = file.buffer.text, lines = text.components(separatedBy: "\n")
    let line = try #require(lines.firstIndex { $0.contains("fun main(") })
    let name = EditorPosition(line: line, character: (lines[line] as NSString).range(of: "main").location)
    #expect(await server.hover(in: file, at: name)?.contents.contains("main") == true)
    // An unsaved mistake, which never gets to the disk.
    project.app.settings.autoSaves = false
    let end = (text as NSString).length, last = lines.count - 1
    let mistake: [Any] = [end, end, "fun  broken() { x: usize = true; }\n", [last, 0, last, 0]]
    #expect(file.buffer.apply(try #require(TextBuffer.Edit(["version": 0, "edits": [mistake]]))))
    try await wait("the mistake", seconds: 30) { hasErrors() }
    let edits = try #require(await server.formatting(of: file, limit: nil))
    #expect(!edits.isEmpty)
    #expect(try String(contentsOfFile: path, encoding: .utf8) == text)
    file.buffer.replace(with: text)
    try await wait("a clean report", seconds: 30) { !hasErrors() }
    await project.app.stopServers()
}
