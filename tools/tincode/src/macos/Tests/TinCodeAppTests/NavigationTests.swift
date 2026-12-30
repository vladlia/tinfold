import AppKit
import EditorModels
import Foundation
import Testing
import WebKit

@testable import TinCodeApp
@testable import TinCodeCore
@testable import TinCodeKit

/// How far the line of the cursor is below the top of an editor.
private let cursorHeight =
    "Math.round(document.querySelector('.cm-activeLine').getBoundingClientRect().top"
    + " - document.querySelector('.cm-scroller').getBoundingClientRect().top)"

private func filler(_ count: Int) -> String { (0..<count).map { "// line \($0)\n" }.joined() }

extension Trial {
    var browser: SourceBrowser? { if case .peek(let browser)? = model.sheet { browser } else { nil } }
    var review: EditReview? { if case .edit(let review)? = model.sheet { review } else { nil } }

    func moveCursor(_ line: Int, _ character: Int) async throws {
        _ = try await web.evaluateJavaScript("moveEditorCursor(\(line), \(character)); 0")
        try await wait("the cursor") { self.model.cursor == .init(line: line, character: character) }
    }

    /// Waits for the preview of a rename or action.
    func preview() async throws -> EditPlan {
        var plan: EditPlan?
        try await wait("the preview") {
            if case .reviewing(let found)? = self.review?.step { plan = found }
            return plan != nil
        }
        return try #require(plan)
    }

    /// Opens the peek at the cursor and returns its page.
    func peek() async throws -> (SourceBrowser, WKWebView) {
        try await run(.peek)
        try await wait("the peek") { self.browser != nil && self.window.window?.attachedSheet != nil }
        func find(_ view: NSView) -> SourceWebView? { view as? SourceWebView ?? view.subviews.lazy.compactMap(find).first }
        var page: SourceWebView?
        try await wait("its page") {
            page = self.window.window?.attachedSheet?.contentView.flatMap(find)
            return try await page?.evaluateJavaScript("!!document.querySelector('.cm-activeLine')") as? Bool == true
        }
        return (try #require(browser), try #require(page))
    }

    /// Goes to a place in the peek, opens it in the editor and compares the two.
    func openFromPeek(_ browser: SourceBrowser, _ page: WKWebView, line: Int, character: Int, scroll: Int) async throws {
        _ = try await page.evaluateJavaScript(
            "moveEditorCursor(\(line), \(character)); document.querySelector('.cm-scroller').scrollTop = \(scroll); 0")
        try await wait("the place in the peek") {
            browser.page.cursor == .init(line: line, character: character) && browser.page.scroll == Double(scroll)
        }
        let shown = browser.page
        let height = try #require(try await page.evaluateJavaScript("String(\(cursorHeight))") as? String)
        browser.openInEditor?()
        try await wait("the file") { self.workspace.selected?.path == shown.document.file && self.model.sheet == nil }
        let place = shown.filePosition(line: line, character: character)
        try await wait("the place") { self.model.cursor == place }
        var found = ""
        for _ in 0..<50 where found != height {
            found = try await read(cursorHeight)
            try await Task.sleep(for: .milliseconds(20))
        }
        #expect(abs((Int(found) ?? -99) - (Int(height) ?? 99)) <= 1, "\(found) instead of \(height)")
    }
}

extension Windows {
    @Test func definitionsOpenInAPreviewTabAndTheHistoryGoesBack() async throws {
        let far = filler(200) + "fn two() {}\n"
        try await withTrial(["a.rs": "fn one() {}\ntwo();\nnobody();", "b.rs": far]) { trial in
            let file = try await trial.openWithServer("a.rs"), model = trial.model
            try await trial.moveCursor(1, 1)
            try await trial.run(.definition)
            try await wait("the definition") { model.cursor == .init(line: 200, character: 3) }
            #expect(trial.workspace.preview?.name == "b.rs" && trial.workspace.selected?.name == "b.rs")
            try await trial.run(.back)
            try await wait("back") { trial.workspace.selected === file && model.cursor == .init(line: 1, character: 1) }
            #expect(model.action(for: .forward) != nil)
            // Vim has keys of its own for both.
            model.settings.vim = true
            try await wait("Vim") { model.vimMode == "normal" }
            for (key, name) in [("i", "b.rs"), ("o", "a.rs"), ("_", "b.rs"), ("-", "a.rs")] {
                _ = try await trial.web.evaluateJavaScript(
                    "document.querySelector('.cm-content').focus(); document.activeElement.dispatchEvent(new KeyboardEvent('keydown', "
                        + "{key: '\(key)', ctrlKey: true, bubbles: true, cancelable: true})); 0")
                try await wait("Control-\(key)") {
                    trial.workspace.selected?.name == name && model.cursor.line == (name == "a.rs" ? 1 : 200)
                }
            }
            for key in ["g", "d"] { try trial.press(key) }
            try await wait("gd") { trial.workspace.selected?.name == "b.rs" }
            try await trial.run(.back)
            try await trial.shows(file)
            try await trial.moveCursor(2, 1)
            try await trial.run(.definition)
            try await wait("a note") { try await trial.read("!!document.querySelector('.tm-hover-floating')") == "true" }
            #expect(trial.workspace.selected === file)
        }
    }

    @Test func typeDefinitionsOpenInAPreviewTabAndVimGyWorks() async throws {
        let far = filler(50) + "fn BoxType() {}\n"
        try await withTrial(
            ["a.rs": "fn one() {}\nval;\nnobody();", "b.rs": far],
            server: ["typeDefinitions": ["val": "BoxType"]]
        ) { trial in
            let file = try await trial.openWithServer("a.rs"), model = trial.model
            try await trial.moveCursor(1, 1)
            try await trial.run(.typeDefinition)
            try await wait("the type definition") { model.cursor == .init(line: 50, character: 3) }
            #expect(trial.workspace.preview?.name == "b.rs" && trial.workspace.selected?.name == "b.rs")
            try await trial.run(.back)
            try await wait("back") { trial.workspace.selected === file && model.cursor == .init(line: 1, character: 1) }

            model.settings.vim = true
            try await wait("Vim") { model.vimMode == "normal" }
            for key in ["g", "y"] { try trial.press(key) }
            try await wait("gy") { trial.workspace.selected?.name == "b.rs" }
            try await trial.run(.back)
            try await trial.shows(file)

            try await trial.moveCursor(2, 1)
            try await trial.run(.typeDefinition)
            try await wait("no type notice") {
                try await trial.read("document.querySelector('.tm-hover-floating')?.textContent ?? ''")
                    == "No type definition here."
            }
            #expect(trial.workspace.selected === file)
        }
    }

    @Test func aClickWithCommandGoesToTheDefinition() async throws {
        try await withTrial(["a.rs": "one();\n\nfn one() {}"]) { trial in
            _ = try await trial.openWithServer("a.rs")
            _ = try await trial.web.evaluateJavaScript(
                """
                (() => { const line = document.querySelector('.cm-line'), box = line.getBoundingClientRect()
                line.dispatchEvent(new MouseEvent('mousedown', {bubbles: true, cancelable: true, metaKey: true,
                  clientX: box.left + 14, clientY: box.top + 8})) })(); 0
                """)
            try await wait("the definition") { trial.model.cursor == .init(line: 2, character: 3) }
        }
    }

    enum Peeked: CaseIterable { case method, module, library }

    @Test(arguments: Peeked.allCases) func thePeekOpensInTheEditorAtTheSamePlace(peeked: Peeked) async throws {
        let body = (0..<200).map { "        call(\($0));\n" }.joined()
        let text = filler(150) + "mod m {\n    fn two() {\n\(body)    }\n}\n" + filler(150)
        let library = FileManager.default.temporaryDirectory.appendingPathComponent("tincode-\(UUID().uuidString)/x.rs")
        try FileManager.default.createDirectory(at: library.deletingLastPathComponent(), withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: library.deletingLastPathComponent()) }
        try text.write(to: library, atomically: false, encoding: .utf8)
        let path = try #require(Paths.canonical(library.path)), isLibrary = peeked == .library
        let script = isLibrary ? ["library": Paths.uri(path)] : [:]
        try await withTrial(["a.rs": "two();"].merging(isLibrary ? [:] : ["b.rs": text]) { $1 }, server: script) { trial in
            _ = try await trial.openWithServer("a.rs")
            let (browser, page) = try await trial.peek()
            #expect(browser.page.name == "two" && browser.page.code.hasPrefix("fn two() {\n    call(0);"))
            #expect(trial.model.action(for: .save) == nil, "The window waits for the peek")
            if peeked == .module {
                browser.openModule()
                try await wait("the module") {
                    try await page.evaluateJavaScript("document.querySelector('.cm-activeLine')?.textContent") as? String
                        == "    fn two() {"
                }
                try await trial.openFromPeek(browser, page, line: 180, character: 9, scroll: 4000)
                #expect(trial.model.cursor == .init(line: 180, character: 9))
            } else {
                try await trial.openFromPeek(browser, page, line: 40, character: 5, scroll: 700)
                #expect(trial.model.cursor == .init(line: 191, character: 9))
            }
            let file = try #require(trial.workspace.selected)
            #expect(isLibrary ? file.path == path : file.name == "b.rs")
            #expect(trial.workspace.languages.server(of: file)?.state == .ready)
        }
    }

    @Test func referencesOpenFromTheirPane() async throws {
        try await withTrial(["a.rs": "fn one() {}\none();", "b.rs": "\n\n  one();"]) { trial in
            _ = try await trial.openWithServer("a.rs")
            try await trial.moveCursor(1, 0)
            try await trial.run(.references)
            let search = try #require(trial.model.uses)
            try await wait("the uses") { search.count == 3 }
            #expect(trial.model.pane == .uses && search.title == "References of one")
            guard case .found(let files) = search.state else { return }
            await trial.model.open(FileLocation(path: files[1].path, range: files[1].matches[0].range), from: search.server)
            try await wait("the use") { trial.model.cursor == .init(line: 2, character: 2) }
            // Another pane hides the results, and they can come back.
            try await trial.run(.problems)
            #expect(trial.model.drawer == .problems && trial.model.uses === search)
            trial.model.openUses()
            #expect(trial.model.drawer == .uses && search.count == 3)
            trial.model.closeUses()
            #expect(trial.model.drawer == nil && trial.model.pane == .editor && trial.model.uses == nil)
        }
    }

    @Test func aSearchStartsAgainAfterAnEdit() async throws {
        let script = ["delay": ["textDocument/references": 0.3]]
        try await withTrial(["a.rs": "fn one() {}\n\none();"], server: script) { trial in
            let file = try await trial.openWithServer("a.rs")
            try await trial.moveCursor(0, 4)
            try await trial.run(.references)
            let search = try #require(trial.model.uses)
            let end = EditorPosition(line: 2, character: 6)
            #expect(await trial.model.editor.apply([.init(range: .init(start: end, end: end), text: " one();")], to: file.buffer))
            try await wait("the uses in the new text") { search.count == 3 }
            // The name isn't there any more.
            try await trial.run(.references)
            let start = EditorPosition(line: 0, character: 0), other = try #require(trial.model.uses)
            #expect(await trial.model.editor.apply([.init(range: .init(start: start, end: start), text: "\n")], to: file.buffer))
            try await wait("the end") { if case .failed = other.state { true } else { false } }
        }
    }

    @Test func aRenameShowsItsFilesAndCanBeUndone() async throws {
        try await withTrial(["a.rs": "fn one() {}", "b.rs": "one();", "c.rs": "one();"]) { trial in
            // Its text is in the page only after the rename.
            try await trial.workspace.open(trial.folder + "/b.rs")
            let hidden = try #require(trial.workspace.selected), file = try await trial.openWithServer("a.rs")
            try await trial.moveCursor(0, 4)
            try await trial.run(.renameSymbol)
            let review = try #require(trial.review)
            #expect(review.name == "one")
            review.name = "uno"
            trial.model.proceed(with: review)
            #expect(try await trial.preview().files.count == 3)
            // Another program changes a file, so the reader sees the new places first.
            try "one(); one();".write(toFile: trial.folder + "/c.rs", atomically: false, encoding: .utf8)
            trial.model.proceed(with: review)
            try await wait("the notice") { review.notice != nil }
            #expect(try await trial.preview().files[2].matches.count == 2)
            #expect(file.buffer.text == "fn one() {}")
            trial.model.proceed(with: review)
            try await wait("the end") { trial.model.sheet == nil }
            #expect(file.buffer.text == "fn uno() {}" && hidden.buffer.text == "uno();")
            #expect(try trial.disk("c.rs") == "uno(); uno();")
            for (tab, text) in [(file, "fn one() {}"), (hidden, "one();")] {
                trial.workspace.select(tab)
                try await trial.shows(tab)
                try trial.menu("undo:")
                try await wait("undo in \(tab.name)") { tab.buffer.text == text }
            }
        }
    }

    @Test func aRenameEndsIfTheNameMoves() async throws {
        try await withTrial(["a.rs": "fn one() {}\nfn two() {}", "b.rs": "two();"]) { trial in
            let file = try await trial.openWithServer("a.rs")
            try await trial.moveCursor(0, 4)
            try await trial.run(.renameSymbol)
            let review = try #require(trial.review)
            review.name = "uno"
            trial.model.proceed(with: review)
            _ = try await trial.preview()
            try "fn two() {}\nfn one() {}".write(toFile: trial.folder + "/a.rs", atomically: false, encoding: .utf8)
            trial.model.proceed(with: review)
            try await wait("the end") { if case .failed = review.step { true } else { false } }
            #expect(try file.buffer.text == trial.disk("a.rs") && trial.disk("b.rs") == "two();")
        }
    }

    @Test func quickFixesChangeOneFileAtOnceAndSeveralAfterAPreview() async throws {
        try await withTrial(["a.rs": "bad x", "b.rs": "y"]) { trial in
            let file = try await trial.openWithServer("a.rs"), model = trial.model
            try await wait("the report") { model.problemCount(.error) == 1 }
            for (index, text) in [(0, " x"), (1, "late  x")] {
                try await trial.run(.quickFix)
                try await wait("the choices") { model.picker?.items.isEmpty == false }
                // The first fix is gone after it is done.
                model.choose(index == 0 ? 0 : (model.picker?.items.count ?? 0) - 1)
                if index == 1 {
                    #expect(try await trial.preview().files.count == 2)
                    model.proceed(with: try #require(trial.review))
                }
                try await wait("the fix") { file.buffer.text == text }
            }
            try await wait("the other file") { try trial.disk("b.rs") == "late y" && model.sheet == nil }
        }
    }

    @Test func shiftedAndSettingsShortcutsWorkThroughWindow() async throws {
        try await withTrial(["a.txt": "hello"]) { trial in
            let window = try #require(trial.window.window)
            let number = window.windowNumber
            func keyEvent(_ chars: String, code: UInt16, _ flags: NSEvent.ModifierFlags) throws -> NSEvent {
                try #require(NSEvent.keyEvent(
                    with: .keyDown, location: .zero, modifierFlags: flags, timestamp: 1,
                    windowNumber: number, context: nil, characters: chars,
                    charactersIgnoringModifiers: chars, isARepeat: false, keyCode: code))
            }

            // ⇧⌘/ produces "?" on US keyboard; ShortcutWindow must still open Shortcut Guide.
            let helpEvent = try keyEvent("?", code: 44, [.shift, .command])
            #expect(AppCommand(event: helpEvent) == .shortcutGuide)
            #expect(window.performKeyEquivalent(with: helpEvent))
            try await wait("shortcuts sheet") {
                if case .shortcuts? = trial.model.sheet { true } else { false }
            }
            trial.model.sheet = nil
            try await wait("shortcuts sheet dismissed") { window.attachedSheet == nil }

            // ⌘, opens Settings sheet.
            let settingsEvent = try keyEvent(",", code: 43, [.command])
            #expect(AppCommand(event: settingsEvent) == .settings)
            #expect(window.performKeyEquivalent(with: settingsEvent))
            try await wait("settings sheet") {
                if case .settings? = trial.model.sheet { true } else { false }
            }
            trial.model.sheet = nil
            try await wait("settings sheet dismissed") { window.attachedSheet == nil }

            // ⇧⌘. produces ">" on US keyboard; must toggle showsIgnored.
            let ignoredEvent = try keyEvent(">", code: 47, [.shift, .command])
            #expect(AppCommand(event: ignoredEvent) == .showIgnored)
            #expect(window.performKeyEquivalent(with: ignoredEvent))
            try await wait("showsIgnored toggles") { trial.workspace.showsIgnored }
        }
    }

    @Test func runWithoutMainTinOpensConfigurationSheet() async throws {
        try await withTrial(["helper.tin": "fun helper() {}"]) { trial in
            try await trial.run(.run)
            if case .runConfig? = trial.model.sheet {
                // Expected: no main.tin so Run Configuration sheet opens.
            } else {
                Issue.record("Expected runConfig sheet when no main.tin exists")
            }
        }
    }

    @Test func findInFilesSearchesEditsAndJumpsToTheMatch() async throws {
        try await withTrial(["a.txt": "old", "b.txt": "first\n  TARGET"]) { trial in
            let edited = try await trial.open("a.txt")
            try await trial.type("target", over: 0..<3)
            try await trial.run(.findInFiles)
            let picker = try #require(trial.model.picker)
            picker.query = "target"
            try await wait("both matches") { picker.items.count == 2 }
            #expect(picker.items.map(\.details) == ["a.txt:1", "b.txt:2"])
            trial.model.choose(1)
            try await wait("the matching column") {
                trial.workspace.selected?.name == "b.txt" && trial.model.cursor == .init(line: 1, character: 2)
            }
            try FileManager.default.removeItem(atPath: edited.path)
            await edited.checkDisk()
            try await trial.run(.findInFiles)
            let retained = try #require(trial.model.picker)
            retained.query = "target"
            try await wait("retained edits") { !retained.isSearching }
            let index = try #require(retained.items.firstIndex { $0.details == "a.txt:1" })
            trial.model.choose(index)
            try await wait("return to the retained tab") { trial.workspace.selected === edited }
        }
    }

    @Test func quickOpenFindsAndOpensAFile() async throws {
        try await withTrial(["a.txt": "alpha", "b.txt": "beta", "notes.md": "hello"]) { trial in
            let model = trial.model
            try await trial.run(.quickOpen)
            let picker = try #require(model.picker)
            try await wait("all files") { picker.items.count == 3 }
            picker.query = "not"
            try await wait("filtered files") { picker.items.map(\.title) == ["notes.md"] }
            model.choose(picker.selection)
            try await wait("the file opens") {
                trial.workspace.selected?.name == "notes.md" && model.picker == nil
            }
            #expect(trial.workspace.preview == nil, "Quick Open opens a permanent tab")
            #expect(model.pane == .editor)
        }
    }

    @Test func symbolsNarrowWhileTyping() async throws {
        try await withTrial(["a.rs": "fn one() {}\nfn two() {}", "b.rs": "\nfn twelve() {}"]) { trial in
            _ = try await trial.openWithServer("a.rs")
            let model = trial.model
            for (command, all, some, file) in [
                (AppCommand.symbols, 2, ["two"], "a.rs"), (.workspaceSymbols, 3, ["two", "twelve"], "b.rs"),
            ] {
                try await trial.run(command)
                let picker = try #require(model.picker)
                try await wait("all symbols") { picker.items.count == all }
                picker.query = "tw"
                // Return can be faster than the answer.
                if command == .symbols { model.choose(picker.selection) } else {
                    try await wait("some symbols") { picker.items.map(\.title) == some }
                    picker.step(-1)
                    model.choose(picker.selection)
                }
                try await wait("the place") {
                    trial.workspace.selected?.name == file && model.cursor == .init(line: 1, character: 3)
                }
                #expect(model.picker == nil)
            }
        }
    }

    @Test func aClickChoosesWhatTheReaderSees() async throws {
        try await withTrial(["a.rs": "fn one() {}\nfn two() {}\nfn twelve() {}"]) { trial in
            _ = try await trial.openWithServer("a.rs")
            try await trial.run(.symbols)
            let picker = try #require(trial.model.picker)
            try await wait("all symbols") { picker.items.count == 3 }
            picker.query = "t"
            #expect(picker.isSearching)
            trial.model.choose(picker.items[2])
            try await wait("the place") { trial.model.cursor == .init(line: 2, character: 3) }
        }
    }

    @Test func theServerColorsNames() async throws {
        try await withTrial(["a.rs": "x\nfn one() {}", "b.txt": "fn one() {}"]) { trial in
            _ = try await trial.openWithServer("a.rs")
            let names = "[...document.querySelectorAll('.tm-token-function')].map(e => e.textContent).join()"
            try await wait("the color") { try await trial.read(names) == "one" }
            // It moves with the text, and new names follow after a moment.
            try await trial.type("fn two() {}\n")
            #expect(try await trial.read(names) == "one")
            try await wait("the new name") { try await trial.read(names) == "two,one" }
            let color = "getComputedStyle(document.querySelector('.tm-token-function')).color"
            #expect(try await trial.read(color) != trial.read("getComputedStyle(document.body).color"))
            _ = try await trial.open("b.txt")
            #expect(try await trial.read(names) == "")
            #expect(trial.model.obstacle(to: .references) != nil && trial.model.action(for: .definition) == nil)
        }
    }
}
