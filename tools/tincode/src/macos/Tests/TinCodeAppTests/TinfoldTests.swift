import EditorModels
import Foundation
import Testing

@testable import TinCodeApp
@testable import TinCodeCore
@testable import TinCodeKit

private let repository = (0..<7).reduce(URL(fileURLWithPath: #filePath)) { url, _ in
    url.deletingLastPathComponent()
}.path
private let realServer = repository + "/build/lsp/tinfold-lsp"

private let project = [
    "shapes.tin": """
        // Things with a size.
        pub type Sized trait {
            fun size(a: Self) -> usize;
        }

        pub type Box struct {
            side: usize;
        }

        impl Sized for Box {
            // The whole area.
            fun size(a: Self) -> usize {
                return twice(a.side);
            }
        }

        pub fun twice(n: usize) -> usize {
            return n * 2;
        }

        """ + String(repeating: "// The file can scroll.\n", count: 60),
    "main.tin": """
        import shapes "shapes"
        import vec "std/vec"

        fun main() {
            b := shapes.Box { side = 2 };
            _n := shapes.twice(shapes.Sized.size[shapes.Box](b));
            items := vec.new[usize]();
        }

        """,
    "other.tin": """
        import shapes "shapes"

        pub fun four() -> usize {
            return shapes.twice(2);
        }

        """,
]

/// Every feature of the real server, which `tools/lsp/build.sh` builds.
extension Windows {
    @Test(.enabled(if: FileManager.default.isExecutableFile(atPath: realServer), "tools/lsp/build.sh builds it"))
    func tinfoldHasEveryFeature() async throws {
        let entry: [String: Any] = ["command": [realServer], "initializationOptions": ["libraryRoot": repository + "/lib"]]
        try await withTrial(project, languages: ["tinfold": entry]) { trial in
            let file = try await trial.openWithServer("main.tin"), model = trial.model
            @MainActor func place(_ text: String, in file: OpenFile) throws -> EditorPosition {
                let lines = file.buffer.text.components(separatedBy: "\n")
                let line = try #require(lines.firstIndex { $0.contains(text) })
                return .init(line: line, character: (lines[line] as NSString).range(of: text).location)
            }
            @MainActor func go(to text: String) async throws {
                let shown = try #require(trial.workspace.selected), place = try place(text, in: shown)
                try await trial.moveCursor(place.line, place.character)
            }
            for command in AppCommand.allCases where command.feature != nil {
                #expect(model.obstacle(to: command) == nil, "\(command)")
            }
            try await wait("semantic colors") {
                try await trial.read("document.querySelectorAll('.tm-token-function').length > 1") == "true"
            }

            // The peek of an indented method, of a module and of a library file.
            for (origin, name, code, asksModule) in [
                ("shapes.tin", "size(a: Self) -> usize {", "// The whole area.\nfun size(", false),
                ("main.tin", "twice(", "// Things", true),
                ("main.tin", "new[", "// Creates an empty zero-capacity buffer", false),
            ] {
                _ = try await trial.openWithServer(origin)
                try await go(to: name)
                let (browser, page) = try await trial.peek()
                if asksModule { browser.openModule() }
                #expect(browser.page.code.hasPrefix(code), "\(browser.page.code.prefix(80))")
                try await wait("its text") {
                    try await page.evaluateJavaScript("document.querySelector('.cm-line')?.textContent") as? String
                        == browser.page.code.components(separatedBy: "\n")[0]
                }
                try await trial.openFromPeek(browser, page, line: 1, character: 4, scroll: 0)
            }
            #expect(trial.workspace.selected?.path == repository + "/lib/std/vec.tin")
            let library = try #require(trial.workspace.selected)
            #expect(trial.workspace.languages.server(of: library)?.can(.definition) == true)

            // Go to Type Definition on `b` (type shapes.Box) and Functions for Type on `usize`.
            trial.workspace.select(file)
            try await trial.shows(file)
            try await go(to: "b :=")
            try await trial.run(.typeDefinition)
            try await wait("type definition in shapes.tin") {
                trial.workspace.selected?.name == "shapes.tin"
            }

            trial.workspace.select(file)
            try await trial.shows(file)
            try await go(to: "usize")
            try await trial.run(.typeFunctions)
            try await wait("type functions popup") {
                try await trial.read("document.querySelectorAll('.tm-functions > div button').length > 0") == "true"
            }
            let popupText = try await trial.read("document.querySelector('.tm-functions')?.textContent ?? ''")
            #expect(popupText.contains("usize"))
            #expect(popupText.contains("twice"))
            // Filter to `twice` and press Enter to jump to its definition in shapes.tin.
            _ = try await trial.web.evaluateJavaScript(
                """
                (() => {
                  const input = document.querySelector('.tm-functions input');
                  input.value = 'twice';
                  input.dispatchEvent(new Event('input', {bubbles: true}));
                })(); 0
                """)
            try await wait("filtered to twice") {
                try await trial.read(
                    "document.querySelectorAll('.tm-functions > div button').length === 1 && document.querySelector('.tm-functions > div button').textContent.includes('twice')"
                ) == "true"
            }
            _ = try await trial.web.evaluateJavaScript(
                "document.querySelector('.tm-functions input')?.dispatchEvent(new KeyboardEvent('keydown', {key: 'Enter', bubbles: true})); 0")
            try await wait("opened twice in shapes.tin") {
                guard trial.workspace.selected?.name == "shapes.tin" else { return false }
                return try await trial.read("!document.querySelector('.tm-functions')") == "true"
            }

            // A name in two open files and a closed one.
            try await trial.workspace.open(trial.folder + "/shapes.tin")
            let shapes = try #require(trial.workspace.selected)
            try await trial.shows(shapes)
            try await go(to: "twice(n")
            try await trial.run(.references)
            try await wait("the uses") { model.uses?.count == 4 }
            model.closeUses()
            try await trial.run(.renameSymbol)
            let review = try #require(trial.review)
            #expect(review.name == "twice")
            review.name = "size of"
            model.proceed(with: review)
            try await wait("the refusal of a name with a space") { review.refusal != nil }
            review.name = "double"
            model.proceed(with: review)
            #expect(try await trial.preview().files.map(\.matches.count) == [1, 1, 2])
            model.proceed(with: review)
            try await wait("the new name") { model.sheet == nil }
            #expect(file.buffer.text.contains("shapes.double(shapes") && shapes.buffer.text.contains("fun double("))
            #expect(try trial.disk("other.tin").contains("shapes.double(2)"))

            // The quick fix for an import that nothing uses any more.
            trial.workspace.select(file)
            try await trial.shows(file)
            #expect(trial.workspace.languages.report(on: file)?.diagnostics.contains { $0.severity == .error } != true)
            let line = try place("    items", in: file)
            #expect(await model.editor.apply(
                [EditorEdit(range: .init(start: line, end: .init(line: line.line + 1, character: 0)), text: "")], to: file.buffer))
            try await wait("the warning") { trial.workspace.languages.report(on: file)?.diagnostics.count == 1 }
            try await go(to: "vec")
            try await trial.run(.quickFix)
            try await wait("the fix") { model.picker?.items.isEmpty == false }
            model.choose(0)
            try await wait("no import") { !file.buffer.text.contains("std/vec") }
            try await wait("no warning") { trial.workspace.languages.report(on: file)?.diagnostics.isEmpty != false }

            // Symbols, also from a file that changed on disk.
            try "pub fun late_name() {}\n".write(toFile: trial.folder + "/late.tin", atomically: false, encoding: .utf8)
            try await wait("the new symbol") {
                try await trial.run(.workspaceSymbols)
                let picker = try #require(model.picker)
                picker.query = "late_n"
                try await wait("an answer") { !picker.isSearching }
                return picker.items.count == 1
            }
            model.choose(0)
            try await wait("the new file") { trial.workspace.selected?.name == "late.tin" }
            trial.workspace.select(shapes)
            try await trial.run(.symbols)
            try await wait("the symbols") { model.picker?.items.contains { $0.title == "double" } == true }
        }
    }
}
