import EditorModels
import Testing

@testable import TinCodeKit

@Test func aPageContainsOnlyItsOwnCode() throws {
    func page(_ code: String, line: Int, character: Int) throws -> SourcePage {
        let source = try #require(
            EditorSource([
                "name": "f", "path": "/f.tin", "code": code, "line": line, "character": character,
                "cursorLine": line, "cursorCharacter": character, "inSameFile": false,
            ]))
        return SourcePage(
            source,
            document: SourceDocument(text: "", file: "f.tin", place: "f.tin"))
    }
    // `fun a() { b(); } fun b() {}` has two functions on one line.
    let first = try page("fun a() { b(); }", line: 2, character: 0)
    #expect(first.contains(.init(line: 2, character: 10)))
    #expect(!first.contains(.init(line: 2, character: 21)))
    let second = try page("fun b() {}", line: 2, character: 17)
    #expect(second.contains(.init(line: 2, character: 21)))
    #expect(!second.contains(.init(line: 2, character: 4)))
    #expect(!second.contains(.init(line: 3, character: 0)))
}
