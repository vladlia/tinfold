import EditorModels
import Testing

/// A part of a change can break the text.
@Test func oneBrokenEditRefusesThemAll() {
    let place = ["line": 0, "character": 0]
    let good = ["range": ["start": place, "end": place], "newText": "x"] as [String: Any]
    #expect(EditorEdit.list([good, good])?.count == 2)
    #expect(EditorEdit.list([good, ["newText": "y"]]) == nil)
}

/// The page would move a wrong place to the nearest one, and a rename must not.
@MainActor @Test func editsApplyOnlyWhereTheyFit() {
    func edit(_ line: Int, _ from: Int, _ to: Int, _ text: String) -> EditorEdit {
        EditorEdit(
            range: .init(start: .init(line: line, character: from), end: .init(line: line, character: to)), text: text)
    }
    let text = "é🦊 one\none two"
    #expect(EditorEdit.apply([edit(1, 0, 3, "1"), edit(0, 4, 7, "1"), edit(1, 7, 7, "a"), edit(1, 7, 7, "b")], to: text)
        == "é🦊 1\n1 twoab")
    #expect(EditorEdit.apply([edit(2, 0, 0, "\n")], to: text) == text + "\n")
    for wrong in [[edit(0, 0, 9, "")], [edit(3, 0, 0, "")], [edit(0, 2, 5, ""), edit(0, 4, 6, "")]] {
        #expect(EditorEdit.apply(wrong, to: text) == nil)
    }
    let buffer = TextBuffer(text: text, place: .init(cursor: 7))
    #expect(buffer.wordAtCursor == "one")
    #expect(buffer.apply([edit(0, 4, 7, "")]) && buffer.version == 1 && !buffer.apply([edit(9, 0, 0, "")]))
}

/// Servers name a parameter by its text or by its place.
@Test func aSignatureMarksItsPresentParameter() {
    func marked(_ label: String, _ parameters: [Any], _ active: Int) -> Range<Int>? {
        let signature: [String: Any] = ["label": label, "parameters": parameters.map { ["label": $0] }]
        return EditorSignature(["signatures": [signature], "activeParameter": active])?.parameter
    }
    #expect(marked("min(int, int)", ["int", "int"], 0) == 4..<7)
    #expect(marked("min(int, int)", ["int", "int"], 1) == 9..<12)
    #expect(marked("a(a)", ["a"], 0) == 2..<3)
    #expect(marked("f(é, 😀 b)", [[2, 3], [5, 9]], 1) == 5..<9)
    #expect(marked("f()", [], 0) == nil && marked("f(a)", ["b"], 0) == nil)
}
