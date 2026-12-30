import AppKit
import Testing

@testable import TinCodeKit

private enum Sample: String, CaseIterable, Shortcut {
    case palette = "⇧⌘P"
    case peek = "⌥⌘I"
    case down = "⌘⇟"
    case zoom = "⌘="

    var label: String { "Sample" }
}

@MainActor
private func command(_ key: String, _ modifiers: NSEvent.ModifierFlags, code: UInt16) -> Sample? {
    NSEvent.keyEvent(
        with: .keyDown, location: .zero, modifierFlags: modifiers, timestamp: 0, windowNumber: 0, context: nil,
        characters: key, charactersIgnoringModifiers: key, isARepeat: false, keyCode: code
    ).flatMap(Sample.init(event:))
}

@MainActor
@Test func shortcutsMatchTheirEvents() {
    #expect(command("p", [.command, .shift], code: 35) == .palette)
    #expect(command("i", [.command, .option], code: 34) == .peek)
    #expect(command("p", .command, code: 35) == nil)
    #expect(command("p", .shift, code: 35) == nil)
}

@Test func shortcutsShowReadableKeys() {
    #expect(Sample.down.keys == "⌘PgDown")
    #expect(Sample.zoom.keys == "⌘+")
    #expect(Sample.palette.hint(for: "Open") == "Open (⇧⌘P)")
    #expect(SheetCommand.done.keys == "Esc")
    #expect(SheetCommand.module.keys == "⇧⌘M")
    #expect(SheetCommand("i", modifiers: [.command, .shift, .option, .control]).keys == "⌃⌥⇧⌘I")
}
