import SwiftUI
import TinCodeKit

/// Builds TinCode's shared `ShortcutGuideView` with menu sections and TinCode-specific Vim commands.
@MainActor enum TinCodeShortcuts {
    private static let leftTitles = ["File", "Edit", "Go"]
    private static let rightTitles = ["Code", "View"]

    private static let commandsBySection: [String: [AppCommand]] = Dictionary(
        grouping: AppCommand.allCases, by: \.sectionTitle)

    private static let extraVimLeft: [ShortcutSection] = [
        ShortcutSection(
            title: "Navigate & Tabs",
            entries: [
                ShortcutEntry(keys: "gy", label: "Go to type definition"),
                ShortcutEntry(keys: "gH", label: "Functions for Type"),
                ShortcutEntry(keys: "gr", label: "References"),
                ShortcutEntry(keys: "gs  gS", label: "Symbols in file or workspace"),
                ShortcutEntry(keys: "gp", label: "Quick Open"),
                ShortcutEntry(keys: "gt  gT", label: "Next or previous tab"),
                ShortcutEntry(keys: "ga", label: "Quick Fix"),
                ShortcutEntry(keys: "gR", label: "Rename symbol"),
                ShortcutEntry(keys: "]c  [c", label: "Next or previous Git change"),
                ShortcutEntry(keys: ":w  :q  :wq", label: "Save, close tab, or save & close"),
            ])
    ]

    private static func sections(_ titles: [String]) -> [ShortcutSection] {
        titles.compactMap { title in
            let entries = (commandsBySection[title] ?? []).map { ShortcutEntry(keys: $0.keys, label: $0.label) }
            return entries.isEmpty ? nil : ShortcutSection(title: title, entries: entries)
        }
    }

    static func makeView(
        showingVim: Bool = false, showsModeToggle: Bool = true, onDismiss: (() -> Void)? = nil
    ) -> ShortcutGuideView {
        ShortcutGuideView(
            leftSections: sections(leftTitles),
            rightSections: sections(rightTitles),
            extraVimLeft: extraVimLeft,
            shortcutsFooter: "⌃Space or \(AppCommand.complete.keys) autocompletes · \(AppCommand.keystrokes.keys) keystrokes · ⇧⇧ focus scope · ⌃⌃ quick HUD",
            vimFooter: "\(AppCommand.vim.keys) toggles Vim mode · ⌃⌃ quick HUD",
            showingVim: showingVim,
            showsModeToggle: showsModeToggle,
            onDismiss: onDismiss)
    }
}
