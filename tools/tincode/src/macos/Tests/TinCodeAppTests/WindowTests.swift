import AppKit
import EditorModels
import Foundation
import Testing
import WebKit

@testable import TinCodeApp
@testable import TinCodeCore
@testable import TinCodeKit

/// One page at a time, because each one needs the focus.
@MainActor @Suite(.serialized) struct Windows {
    @Test func undoSurvivesATabSwitchASaveAndAReload() async throws {
        try await withTrial(["a.txt": "one", "b.txt": "other"]) { trial in
            let file = try await trial.open("a.txt")
            try await trial.type("x")
            try file.save()
            _ = try await trial.open("b.txt")
            // The hidden text changes on disk too.
            try "two".write(toFile: trial.folder + "/a.txt", atomically: false, encoding: .utf8)
            try await wait("the reload") { file.buffer.text == "two" }
            #expect(!file.isEdited && file.status == .normal)
            trial.workspace.select(file)
            try await trial.shows(file)
            for text in ["xone", "one"] {
                try trial.menu("undo:")
                try await wait("undo to \(text)") { file.buffer.text == text }
            }
            for text in ["xone", "two"] {
                try trial.menu("redo:")
                try await wait("redo to \(text)") { file.buffer.text == text }
            }
        }
    }

    @Test func theTextSurvivesTheWebProcess() async throws {
        try await withTrial(["a.txt": "one", "b.txt": "other"]) { trial in
            let hidden = try await trial.open("b.txt")
            try await trial.type("hidden ")
            let file = try await trial.open("a.txt")
            try await trial.type("unsaved ")
            try trial.web.perform(Selector(("_killWebContentProcessAndResetState")))
            try await wait("the page comes back") {
                (try? await trial.read("document.querySelector('.cm-line')?.textContent")) == "unsaved one"
            }
            try await trial.type("more ")
            #expect(file.buffer.text.contains("more ") && file.buffer.text.contains("unsaved "))
            trial.workspace.select(hidden)
            try await trial.shows(hidden)
            #expect(hidden.buffer.text == "hidden other" && hidden.isEdited)
        }
    }

    /// The reader's edit is on its way while the file is read.
    @Test func typingDuringAReloadIsAConflict() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            let file = try await trial.open("a.txt")
            trial.typeWithoutWaiting("x")
            #expect(file.buffer.version == 0, "The app doesn't know about the edit yet")
            #expect(await !trial.model.editor.replace(file.buffer, with: "two"))
            #expect(file.buffer.text == "xone")
        }
    }

    @Test func onlyTheChangeTravels() async throws {
        let line = "a line of some length with a fox 🦊 in it\n"
        let text = String(repeating: line, count: 1_000)
        try await withTrial(["a.txt": text]) { trial in
            let file = try await trial.open("a.txt")
            _ = try await trial.web.evaluateJavaScript(
                """
                window.sizes = []; const handler = webkit.messageHandlers.editor, send = handler.postMessage.bind(handler)
                handler.postMessage = m => { sizes.push(JSON.stringify(m).length); send(m) }; 0
                """)
            try await trial.type("é")
            #expect(file.buffer.text == "é" + text)
            let largest = try #require(Int(try await trial.read("Math.max(...sizes)")))
            #expect(largest > 0 && largest < 300, "\(largest) characters")
        }
    }

    @Test func aTabKeepsItsPlace() async throws {
        let text = (1...3000).map { "line \($0)" }.joined(separator: "\n")
        try await withTrial(["a.txt": text, "b.txt": "other"]) { trial in
            let file = try await trial.open("a.txt")
            _ = try await trial.web.evaluateJavaScript(
                "moveEditorCursor(1500, 3); document.querySelector('.cm-scroller').scrollTop = 20000; 0")
            try await wait("the scroll arrives") { file.buffer.place.scroll > 19000 }
            let place = file.buffer.place
            #expect(place.line == 1501)
            // Once with the page's own state, and once from the closed tab.
            for closes in [false, true] {
                _ = try await trial.open("b.txt")
                if closes {
                    await trial.workspace.close(file) { _ in .cancel }
                    try await trial.workspace.reopen()
                } else {
                    trial.workspace.select(file)
                }
                try await wait("the place returns, closed \(closes)") {
                    await trial.model.editor.flush()
                    let now = trial.workspace.selected?.buffer.place
                    return now?.cursor == place.cursor && abs((now?.scroll ?? 0) - place.scroll) < 40
                }
            }
        }
    }

    @Test func aReloadCanLockTheText() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            let file = try await trial.open("a.txt")
            try await trial.type("x")
            try file.save()
            try Data([0x63, 0x61, 0x66, 0xE9]).write(to: URL(fileURLWithPath: file.path))
            try await wait("the reload") { file.readOnly != nil }
            #expect(file.buffer.text == "café")
            try await wait("the lock") {
                try await trial.read("!!document.querySelector('.cm-content[aria-readonly=true]')") == "true"
            }
            try await trial.type("y")
            #expect(file.buffer.text == "café" && !file.isEdited)
        }
    }

    @Test func aClosedTextLeavesTheMemory() async throws {
        try await withTrial(["a.txt": "one", "b.txt": "other"]) { trial in
            var file: OpenFile? = try await trial.open("a.txt")
            weak let buffer = file?.buffer
            _ = try await trial.open("b.txt")
            await trial.model.close(try #require(file))
            file = nil
            try await wait("the text goes") { buffer == nil }
        }
    }

    @Test func aNewNameChangesTheHighlighting() async throws {
        try await withTrial(["a.txt": "fun main() {}", "b.txt": "other"]) { trial in
            let file = try await trial.open("a.txt"), colors = "document.querySelectorAll('.cm-line span').length > 0"
            #expect(try await trial.read(colors) == "false")
            // Once on screen, and once behind another tab.
            for (name, expected) in [("a.tin", "true"), ("a.txt", "false")] {
                if name == "a.txt" { _ = try await trial.open("b.txt") }
                try trial.workspace.rename(file.path, to: name)
                trial.workspace.select(file)
                try await trial.shows(file)
                try await wait(name) { try await trial.read(colors) == expected }
            }
        }
    }

    /// The menu must not delete something that the reader can't see.
    @Test func onlyTheVisibleSelectionCanGoToTheTrash() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            let model = trial.model
            model.pane = .files
            model.treeSelection = trial.folder + "/a.txt"
            #expect(model.action(for: .trash) != nil && model.action(for: .rename) != nil)
            model.pane = .editor
            #expect(model.action(for: .trash) == nil && model.action(for: .rename) == nil)
            model.pane = .files
            for path in [trial.folder, "/etc/hosts"] {
                model.treeSelection = path
                #expect(model.action(for: .trash) == nil)
            }
        }
    }

    @Test func namingEndsBeforeTheFieldLosesTheFocus() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            trial.model.naming = .rename(trial.folder + "/a.txt")
            trial.model.finishNaming("b.txt")
            #expect(trial.model.naming == nil)
            try await wait("the new name") { (try? trial.disk("b.txt")) == "one" }
        }
    }

    @Test func readOnlyTextStaysAsItIs() async throws {
        try await withTrial([:]) { trial in
            try Data([0x63, 0x61, 0x66, 0xE9]).write(to: URL(fileURLWithPath: trial.folder + "/latin.txt"))
            let file = try await trial.open("latin.txt")
            try await trial.type("x")
            #expect(file.buffer.text == "café" && !file.isEdited)
        }
    }

    @Test(arguments: [CloseAnswer.save, .discard, .cancel])
    func closingAWindowAsksAboutUnsavedText(answer: CloseAnswer) async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            _ = try await trial.open("a.txt")
            try await trial.type("x")
            let window = try #require(trial.window.window)
            // A click on the close button would run the event loop, and its end stops a test process.
            #expect(!trial.window.windowShouldClose(window))
            try await wait("the question") { window.attachedSheet != nil }
            let response: [CloseAnswer: NSApplication.ModalResponse] = [
                .save: .alertFirstButtonReturn, .cancel: .alertSecondButtonReturn, .discard: .alertThirdButtonReturn,
            ]
            window.endSheet(try #require(window.attachedSheet), returnCode: try #require(response[answer]))
            try await wait("the answer") { window.attachedSheet == nil && trial.app.open.isEmpty == (answer != .cancel) }
            #expect(try trial.disk("a.txt") == (answer == .save ? "xone" : "one"))
        }
    }

    @Test func quittingWaitsForTheAnswers() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            _ = try await trial.open("a.txt")
            try await trial.type("x")
            trial.model.ask = { _ in .cancel }
            #expect(await !trial.delegate.canQuit())
            trial.model.ask = { _ in .save }
            #expect(await trial.delegate.canQuit())
            #expect(try trial.disk("a.txt") == "xone")
        }
    }

    @Test func theEditorShowsWhatTheServerSays() async throws {
        try await withTrial(["a.rs": "bad\nunused", "b.rs": "\n\n  bad"]) { trial in
            let file = try await trial.openWithServer("a.rs"), model = trial.model
            func marks(_ style: String) async throws -> String {
                try await trial.read("document.querySelectorAll('.cm-lintRange-\(style)').length")
            }
            for style in ["error", "warning.tm-unnecessary"] { try await wait(style) { try await marks(style) == "1" } }
            #expect(model.problemCount(.error) == 1 && model.problemCount(.warning) == 1)
            // The same report after an edit that removed the mark.
            try await trial.type("bad", over: 0..<3)
            try await wait("the mark comes back") { try await marks("error") == "1" }
            // The other file has a problem too, which the pane opens.
            let other = try await trial.open("b.rs")
            try await wait("both files") { model.problems.map(\.items.count) == [2, 1] }
            trial.workspace.select(file)
            await model.open(try #require(model.problems.last?.items.first))
            #expect(trial.workspace.selected === other)
            try await wait("the place") { model.place.line == 3 && model.place.column == 3 }
            // The same for a text that the page doesn't have.
            let problem = try #require(model.problems.last?.items.first)
            await model.close(other)
            await model.open(problem)
            try await wait("the place in a new tab") { model.place.line == 3 && model.place.column == 3 }
        }
    }

    @Test func typingAsksTheServer() async throws {
        try await withTrial(["a.rs": "x", "b.txt": "y"]) { trial in
            _ = try await trial.openWithServer("a.rs")
            let options = "[...document.querySelectorAll('.cm-tooltip-autocomplete li')].map(l => l.textContent).join()"
            try await trial.type(":")
            try await wait("completions in the server's order") { try await trial.read(options) == "avocado:,apple" }
            // Accepting an item also brings its import, and one undo takes both back.
            let file = try #require(trial.workspace.selected)
            try await trial.type("ap")
            try await wait("the item that fits") { try await trial.read(options) == "apple" }
            try trial.press("Enter")
            try await wait("the item and its import") { file.buffer.text == "import apple\n:applex" }
            try trial.menu("undo:")
            try await wait("one undo") { !file.buffer.text.contains("import") }
            try trial.press("Escape")
            let shown = "document.querySelector('.tm-hover-floating strong')?.textContent"
            // Letters that follow at once don't lose the question.
            for (text, parameter) in [("f(", "a: int"), ("1,", "b: int")] {
                try await trial.type(text)
                try await wait(parameter) { try await trial.read(shown) == parameter }
            }
            try await trial.type(")")
            try await wait("the end of the call") { try await trial.read(shown) == "undefined" }
        }
    }

    /// The server names the part to replace, and is slower than the reader.
    @Test func completionsFollowTheTyping() async throws {
        let place = ["start": ["line": 0, "character": 0], "end": ["line": 0, "character": 4]]
        let item = ["label": "foobar", "textEdit": ["range": place, "newText": "foobar"]] as [String: Any]
        let script = ["completions": [item], "delay": ["textDocument/completion": 0.3]] as [String: Any]
        try await withTrial(["a.rs": "bar", "b.rs": "x"], server: script) { trial in
            let shown = "document.querySelector('.cm-tooltip-autocomplete li')?.textContent"
            let file = try await trial.openWithServer("a.rs")
            try await trial.type("f")
            try await wait("the item") { try await trial.read(shown) == "foobar" }
            try await trial.type("o")
            try await Task.sleep(for: .milliseconds(100))
            try trial.press("Enter")
            try await wait("the whole word is replaced") { file.buffer.text == "foobar" }
            // The next letter comes before the answer.
            _ = try await trial.openWithServer("b.rs")
            try await trial.type("f")
            try await Task.sleep(for: .milliseconds(200))
            try await trial.type("o")
            try await wait("the item for the new text") { try await trial.read(shown) == "foobar" }
        }
    }

    /// Ending a statement with `;` hides the completion popup so Enter inserts a newline.
    @Test func semicolonDismissesCompletion() async throws {
        try await withTrial(["a.rs": "x"]) { trial in
            let file = try await trial.openWithServer("a.rs")
            let options = "[...document.querySelectorAll('.cm-tooltip-autocomplete li')].map(l => l.textContent).join()"
            try await trial.type(":ap")
            try await wait("the completion list") { try await trial.read(options) == "apple" }
            try await trial.type(";")
            try await wait("the completion list to hide") { try await trial.read(options) == "" }
            try trial.press("Enter")
            try await wait("a newline after the semicolon") { file.buffer.text == ":ap;\nx" }
        }
    }

    @Test func formattingIsOneStep() async throws {
        try await withTrial(["a.rs": "a  b\nc  d", "b.txt": "a  b"]) { trial in
            let file = try await trial.openWithServer("a.rs"), model = trial.model
            try await trial.run(.format)
            #expect(file.buffer.text == "a b\nc d" && file.isEdited)
            try trial.menu("undo:")
            try await wait("one undo") { file.buffer.text == "a  b\nc  d" }
            try await trial.run(.save)
            #expect(try trial.disk("a.rs") == "a  b\nc  d")
            try await trial.type(" ")
            model.settings.formatsOnSave = true
            try await trial.run(.save)
            #expect(try trial.disk("a.rs") == " a b\nc d")
            // A tab that closes while the server formats doesn't save what the reader discards.
            try await trial.type("  ")
            async let saving: Void = trial.run(.save)
            await trial.workspace.close(file) { _ in .discard }
            _ = try await saving
            #expect(try trial.disk("a.rs") == " a b\nc d")
            // A file without a server says why the command is off.
            _ = try await trial.open("b.txt")
            #expect(model.action(for: .format) == nil && model.obstacle(to: .format) != nil)
        }
    }

    @Test func theStatusFollowsTheEditor() async throws {
        try await withTrial(["a.txt": "one\ntwo"]) { trial in
            _ = try await trial.open("a.txt")
            let model = trial.model
            #expect(model.vimMode == nil)
            model.settings.vim = true
            try await wait("Normal mode") { model.vimMode == "normal" }
            for (key, mode) in [("i", "insert"), ("Escape", "normal"), ("v", "visual"), ("Escape", "normal")] {
                try trial.press(key)
                try await wait(mode) { model.vimMode == mode }
            }
            for key in ["0", "j", "l"] { try trial.press(key) }
            try await wait("the cursor") { model.place.line == 2 && model.place.column == 2 }
        }
    }

    /// Return must not run a program of a folder by accident.
    @Test(arguments: [false, true]) func theWindowAsksAboutTrust(allows: Bool) async throws {
        try await withTrial(["a.tin": "one", "run": "#!/bin/sh\nexec sleep 60\n"]) { trial in
            let program = trial.folder + "/build/lsp/tinfold-lsp", window = try #require(trial.window.window)
            try FileManager.default.createDirectory(atPath: Paths.parent(program), withIntermediateDirectories: true)
            try FileManager.default.moveItem(atPath: trial.folder + "/run", toPath: program)
            chmod(program, 0o755)
            let file = try await trial.open("a.tin")
            try await wait("the question") { window.attachedSheet != nil }
            #expect(trial.workspace.languages.servers.isEmpty)
            window.endSheet(
                try #require(window.attachedSheet), returnCode: allows ? .alertSecondButtonReturn : .alertFirstButtonReturn)
            try await wait("the answer") {
                switch trial.workspace.languages.status(of: file) {
                case .server(let server): return allows && server.launch.program == program
                case .unavailable(let reason): return !allows && reason.contains(program)
                case .choosing: return false
                }
            }
        }
    }

    @Test func thePageFollowsTheTheme() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            let color = "getComputedStyle(document.body).backgroundColor"
            for (name, expected) in [(NSAppearance.Name.aqua, "rgb(251, 250, 247)"), (.darkAqua, "rgb(15, 18, 25)")] {
                trial.window.window?.appearance = NSAppearance(named: name)
                try await wait("\(name)") { try await trial.read(color) == expected }
            }
            // A new page has the present theme, not the first one.
            _ = try await trial.web.evaluateJavaScript("window.isOld = true")
            try trial.web.perform(Selector(("_killWebContentProcessAndResetState")))
            try await wait("the new page") { (try? await trial.read("!window.isOld && !!window.showEditor")) == "true" }
            #expect(try await trial.read(color) == "rgb(15, 18, 25)")
        }
    }

    @Test func sidebarWidthIsSavedAndRestored() async throws {
        try await withTrial(["a.txt": "hello"]) { trial in
            @MainActor func findSplitView(in view: NSView) -> NSSplitView? {
                if let split = view as? NSSplitView, split.isVertical { return split }
                for sub in view.subviews {
                    if let found = findSplitView(in: sub) { return found }
                }
                return nil
            }
            let content = try #require(trial.window.window?.contentView)
            try await wait("split view") { findSplitView(in: content) != nil }
            let split = try #require(findSplitView(in: content))
            split.setPosition(340, ofDividerAt: 0)
            split.layoutSubtreeIfNeeded()
            try await wait("sidebar width saved") { trial.workspace.sidebarWidth == 340 }

            // Reopen a window from the saved workspace state and confirm the divider restores.
            let saved = trial.workspace.state
            #expect(saved.sidebarWidth == 340)
            let restored = trial.app.add()
            restored.sidebarWidth = saved.sidebarWidth
            try restored.addRoot(trial.folder)
            let second = WorkspaceWindow(restored, app: trial.app)
            second.showWindow(nil)
            defer { second.close() }
            let secondContent = try #require(second.window?.contentView)
            try await wait("restored split view") {
                guard let s = findSplitView(in: secondContent), let first = s.arrangedSubviews.first else { return false }
                return abs(first.frame.width - 340) < 2
            }
        }
    }

    @Test func twoWayEditorAndFilePaneSyncRespectsSettings() async throws {
        try await withTrial(["a.txt": "alpha", "c.txt": "gamma"]) { trial in
            let model = trial.model
            let nestedDir = trial.folder + "/deep/sub"
            try FileManager.default.createDirectory(atPath: nestedDir, withIntermediateDirectories: true)
            let nested = nestedDir + "/b.txt"
            try "beta".write(toFile: nested, atomically: true, encoding: .utf8)
            let cPath = trial.folder + "/c.txt"

            // Editor -> Files (enabled by default): expands collapsed folders and selects the file.
            #expect(model.workspace.row(nested) == nil)
            try await trial.workspace.open(nested)
            try await wait("nested file revealed and selected") {
                model.treeSelection == nested && model.workspace.row(nested) != nil
            }

            // Files -> Editor (enabled by default): selecting a file opens it in a preview tab.
            model.treeSelection = cPath
            try await wait("c.txt previewed from tree") { model.workspace.selected?.path == cPath }

            // Disabling Files -> Editor stops selection changes from opening files.
            model.settings.openOnTreeSelect = false
            model.treeSelection = trial.folder + "/a.txt"
            try await Task.sleep(for: .milliseconds(150))
            #expect(model.workspace.selected?.path == cPath)

            // Disabling Editor -> Files stops tab switches from moving tree selection.
            model.settings.alwaysSelectOpenedFile = false
            try await trial.workspace.open(nested)
            try await Task.sleep(for: .milliseconds(150))
            #expect(model.treeSelection == trial.folder + "/a.txt")

            // Re-enabling Editor -> Files immediately syncs to the active file.
            model.settings.alwaysSelectOpenedFile = true
            try await wait("tree resynced on toggle") { model.treeSelection == nested }
        }
    }

    @Test func disabledNavigationShortcutsDoNotLeakToEditor() async throws {
        try await withTrial(["a.txt": "    hello"]) { trial in
            let file = try await trial.open("a.txt")
            let window = try #require(trial.window.window)
            #expect(!trial.workspace.canGoBack && !trial.workspace.canGoForward)
            for (key, code) in [("[", UInt16(33)), ("]", UInt16(30))] {
                let event = try #require(NSEvent.keyEvent(
                    with: .keyDown, location: .zero, modifierFlags: .command, timestamp: 0,
                    windowNumber: window.windowNumber, context: nil, characters: key,
                    charactersIgnoringModifiers: key, isARepeat: false, keyCode: code))
                #expect(window.performKeyEquivalent(with: event))
            }
            try await Task.sleep(for: .milliseconds(150))
            #expect(file.buffer.text == "    hello")
        }
    }

    @Test func clickingOutsideQuickOpenClosesIt() async throws {
        try await withTrial(["a.txt": "hello"]) { trial in
            _ = try await trial.open("a.txt")
            let window = try #require(trial.window.window)
            try await trial.run(.quickOpen)
            try await wait("quick open visible") { trial.model.picker?.command == .quickOpen }
            try await Task.sleep(for: .milliseconds(50))
            window.contentView?.layoutSubtreeIfNeeded()
            // Click in the bottom-left corner, well outside the top-centered picker panel.
            let point = NSPoint(x: 24, y: 24)
            let down = try #require(NSEvent.mouseEvent(
                with: .leftMouseDown, location: point, modifierFlags: [], timestamp: 0,
                windowNumber: window.windowNumber, context: nil, eventNumber: 1, clickCount: 1, pressure: 1))
            let up = try #require(NSEvent.mouseEvent(
                with: .leftMouseUp, location: point, modifierFlags: [], timestamp: 0.01,
                windowNumber: window.windowNumber, context: nil, eventNumber: 1, clickCount: 1, pressure: 0))
            window.sendEvent(down)
            window.sendEvent(up)
            try await wait("quick open dismissed") { trial.model.picker == nil }

            // Also verify clicking outside Command Palette dismisses it.
            try await trial.run(.palette)
            try await wait("palette visible") { trial.model.showingPalette }
            try await Task.sleep(for: .milliseconds(50))
            window.contentView?.layoutSubtreeIfNeeded()
            window.sendEvent(down)
            window.sendEvent(up)
            try await wait("palette dismissed") { !trial.model.showingPalette }
        }
    }
}

extension Trial {
    /// Types without waiting for the message about it.
    fileprivate func typeWithoutWaiting(_ text: String) {
        model.editor.web?.evaluateJavaScript(
            "document.querySelector('.cm-content').focus(); document.execCommand('insertText', false, '\(text)')",
            in: nil, in: .page, completionHandler: nil)
    }
}

/// Two commands with the same keys would hide one of them.
@MainActor @Test func everyShortcutReachesOneMenuItem() {
    _ = NSApplication.shared
    let menu = MainMenu.make(recent: AppDelegate(app: Workspaces(folder: URL(fileURLWithPath: "/dev/null"), settings: Settings())))
    func items(_ menu: NSMenu) -> [NSMenuItem] { menu.items + menu.items.compactMap(\.submenu).flatMap(items) }
    let all = items(menu)
    let keys = all.filter { !$0.keyEquivalent.isEmpty }.map { "\($0.keyEquivalentModifierMask.rawValue) \($0.keyEquivalent)" }
    #expect(Set(keys).count == keys.count)
    for command in AppCommand.allCases { #expect(all.count { $0.command == command } == 1, "\(command)") }
}

@MainActor @Test func appIconIsBundled() throws {
    let icon = try #require(AppDelegate.appIcon)
    #expect(icon.size.width > 0 && icon.size.height > 0)
}
