import Foundation
import Testing
@testable import TinCodeCore

@Suite struct TextSearchTests {
    @Test func findsCaseInsensitiveMatchesAndUsesUnsavedBuffers() throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("tinfold-search-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }

        let alpha = dir.appendingPathComponent("alpha.tin").path
        let beta = dir.appendingPathComponent("beta.tin").path
        let bin = dir.appendingPathComponent("blob.bin").path
        try "fun main() {\n    helloWorld();\n}\n".write(toFile: alpha, atomically: true, encoding: .utf8)
        try "old content\n".write(toFile: beta, atomically: true, encoding: .utf8)
        try Data([0x00, 0x68, 0x65, 0x6c, 0x6c, 0x6f]).write(to: URL(fileURLWithPath: bin))

        let files = [
            QuickOpenFile(path: alpha, relative: "alpha.tin"),
            QuickOpenFile(path: beta, relative: "beta.tin"),
            QuickOpenFile(path: bin, relative: "blob.bin"),
        ]
        let matches = TextSearch.search("hello", in: files, unsaved: [beta: "line 0\n  HELLO again\n"])
        #expect(matches.count == 2)
        #expect(matches[0].relative == "alpha.tin")
        #expect(matches[0].line == 1 && matches[0].column == 4)
        #expect(matches[0].lineText == "helloWorld();")
        #expect(matches[1].relative == "beta.tin")
        #expect(matches[1].line == 1 && matches[1].column == 2)
        #expect(matches[1].lineText == "HELLO again")
    }

    @Test func rangesUseOriginalUTF16PositionsAndLineBreaks() {
        let file = QuickOpenFile(path: "test", relative: "test")
        let text = "skip\r\nİFOO foo\r\n😀foo\nCafe\u{301}"
        let hits = TextSearch.search("foo", in: [file], unsaved: [file.path: text])
        #expect(hits.map(\.line) == [1, 2])
        #expect(hits.map(\.column) == [1, 2])
        let accent = TextSearch.search("é", in: [file], unsaved: [file.path: text])
        #expect(accent.first?.range.end.character == 5)
        #expect(TextSearch.search("foo", in: [file], unsaved: [file.path: text], limit: 1).count == 1)
    }

    @Test func skipsOversizedSymlinkTargets() throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }
        let target = dir.appendingPathComponent("large"), link = dir.appendingPathComponent("link")
        try Data(repeating: 65, count: TextSearch.maxFileBytes + 1).write(to: target)
        try FileManager.default.createSymbolicLink(at: link, withDestinationURL: target)
        #expect(TextSearch.search("A", in: [.init(path: link.path, relative: "link")]).isEmpty)
    }

    @MainActor @Test func searchesEditsInAnotherWindowThroughAliases() async throws {
        let project = try Project(["a.txt": "disk"])
        project.app.settings.autoSaves = false
        let owner = project.app.add(), searcher = try project.workspace()
        let file = try await owner.file(project.path("a.txt"))
        owner.type("edit", in: file)
        try FileManager.default.createSymbolicLink(atPath: project.path("link"), withDestinationPath: file.path)
        let input = await searcher.searchFiles()
        let matches = TextSearch.search("edit", in: input.files, unsaved: input.unsaved)
        #expect(matches.map(\.relative) == ["a.txt", "link"])
        #expect(matches.allSatisfy { $0.path == file.path })
    }
}
