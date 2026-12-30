import AppKit
import Testing

@testable import TinCodeApp
@testable import TinCodeKit

@Test func paletteSearch() {
    func matches(_ query: String) -> [CommandMatch<AppCommand>] {
        CommandMatch.search(query, in: AppCommand.allCases)
    }
    let results = matches("  Fi   in ")
    #expect(results.map(\.command) == [.findInFiles, .symbols, .reveal])
    #expect(results.map(\.positions) == [[0, 1, 5, 6], [8, 9, 11, 12], [7, 8, 10, 11]])
    #expect(matches("find").first?.command == .find)
    #expect(matches("def go").first?.command == .definition)
    #expect(matches("type def").first?.command == .typeDefinition)
    #expect(matches("func type").first?.command == .typeFunctions)
    #expect(matches("gtd").first?.positions == [0, 3, 6])
    #expect(matches("gtdef").first?.command == .definition)
    #expect(matches("f find").first?.command == .findInFiles)
    #expect(matches("find find").isEmpty)
    #expect(matches("   ").count == AppCommand.allCases.count)
    #expect(matches("xyz").isEmpty)
}

@MainActor private func press(_ key: String, _ code: UInt16, in window: NSWindow) throws {
    let event = try #require(NSEvent.keyEvent(
        with: .keyDown, location: .zero, modifierFlags: [125, 126].contains(code) ? [.numericPad, .function] : [],
        timestamp: 0, windowNumber: window.windowNumber,
        context: nil, characters: key, charactersIgnoringModifiers: key, isARepeat: false, keyCode: code))
    NSApp.sendEvent(event)
}

extension Windows {
    @Test func paletteKeyboard() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            _ = try await trial.open("a.txt")
            trial.model.focusEditor()
            let window = try #require(trial.window.window)
            try await trial.run(.palette)
            try await wait("palette focus") { window.firstResponder is NSTextView }
            try press("\u{1b}", 53, in: window)
            try await wait("dismiss palette") { !trial.model.showingPalette && window.firstResponder === (try? trial.web) }
            try await Task.sleep(for: .milliseconds(50))
            try await trial.run(.palette)
            try await wait("palette focus") { window.firstResponder is NSTextView }
            let input = try #require(window.firstResponder as? NSTextView)
            try press("n", 45, in: window)
            try press("e", 14, in: window)
            try press("w", 13, in: window)
            await Task.yield()
            #expect(input.string == "new")
            // Simulate a field editor that never forwards arrow commands to its delegate.
            let field = try #require(input.delegate as? NSTextField)
            let delegate = field.delegate
            field.delegate = nil
            try press("\u{f701}", 125, in: window)
            try press("\u{f701}", 125, in: window)
            try press("\u{f700}", 126, in: window)
            field.delegate = delegate
            #expect(input.string == "new")
            try press("\r", 36, in: window)
            try await wait("new folder") { trial.model.naming != nil }
            #expect(trial.model.naming == .create(in: trial.folder, isFolder: true))
        }
    }

    @Test func palettePreservesEditorFocusAfterToggle() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            _ = try await trial.open("a.txt")
            trial.model.focusEditor()
            let window = try #require(trial.window.window)
            let before = trial.workspace.showsIgnored
            try await trial.run(.palette)
            try await wait("palette focus") { window.firstResponder is NSTextView }
            let input = try #require(window.firstResponder as? NSTextView)
            input.insertText("show ign", replacementRange: input.selectedRange())
            try press("\r", 36, in: window)
            try await wait("toggle and return focus") {
                trial.workspace.showsIgnored != before && window.firstResponder === (try? trial.web)
            }
        }
    }

    @Test func paletteOpensAnotherPicker() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            _ = try await trial.open("a.txt")
            trial.model.focusEditor()
            let window = try #require(trial.window.window)
            try await trial.run(.palette)
            try await wait("palette focus") { window.firstResponder is NSTextView }
            let input = try #require(window.firstResponder as? NSTextView)
            input.insertText("fi in", replacementRange: input.selectedRange())
            try press("\r", 36, in: window)
            try await wait("Find in Files") { trial.model.picker?.command == .findInFiles }
            try await wait("picker focus") { window.firstResponder is NSTextView }
            try await Task.sleep(for: .milliseconds(100))
            #expect(window.firstResponder is NSTextView)
            #expect(trial.model.picker?.command == .findInFiles)
            #expect(!trial.model.showingPalette)
        }
    }
}
