import SwiftUI

/// A pre-parsed search query for filtering shortcut lists without repeated work.
public struct ShortcutQuery: Sendable, Equatable {
    let terms: [String]

    public init(_ raw: String) {
        terms = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased()
            .split(whereSeparator: \.isWhitespace)
            .map(String.init)
    }

    public var isEmpty: Bool { terms.isEmpty }

    public func matches(category: String, label: String, keys: String) -> Bool {
        guard !terms.isEmpty else { return true }
        let loweredCategory = category.lowercased()
        let loweredLabel = label.lowercased()
        let loweredKeys = keys.lowercased()
        let parts = splitShortcutParts(keys)
        let mainAliases = mainKeyAliases(parts.main)
        return terms.allSatisfy { term in
            if let modifier = Self.modifierForAlias[term] {
                return parts.modifiers.contains(modifier)
                    || loweredCategory.contains(term)
                    || loweredLabel.contains(term)
            }
            return loweredCategory.contains(term)
                || loweredLabel.contains(term)
                || loweredKeys.contains(term)
                || parts.main.lowercased() == term
                || mainAliases.contains { $0.contains(term) }
        }
    }

    private static let modifierForAlias: [String: Character] = [
        "⌃": "⌃", "ctrl": "⌃", "control": "⌃",
        "⌥": "⌥", "opt": "⌥", "option": "⌥", "alt": "⌥",
        "⇧": "⇧", "shift": "⇧",
        "⌘": "⌘", "cmd": "⌘", "command": "⌘",
    ]
}

/// Matches a shortcut row against a whitespace-separated search query.
public func shortcutMatches(query: String, category: String, label: String, keys: String) -> Bool {
    ShortcutQuery(query).matches(category: category, label: label, keys: keys)
}

private func splitShortcutParts(_ keys: String) -> (modifiers: Set<Character>, main: String) {
    let modifierSet: Set<Character> = ["⌃", "⌥", "⇧", "⌘"]
    var modifiers: Set<Character> = []
    var remainder = keys[...]
    while let first = remainder.first, modifierSet.contains(first) {
        modifiers.insert(first)
        remainder = remainder.dropFirst()
    }
    return (modifiers, String(remainder))
}

private func mainKeyAliases(_ main: String) -> [String] {
    switch main {
    case "↩": ["enter", "return"]
    case "PgUp", "⇞": ["pageup", "pgup"]
    case "PgDown", "⇟": ["pagedown", "pgdown"]
    case "↑": ["up", "arrow"]
    case "↓": ["down", "arrow"]
    case "←": ["left", "arrow"]
    case "→": ["right", "arrow"]
    case "Esc": ["escape"]
    case "/": ["slash", "?"]
    case "\\": ["backslash"]
    case "[": ["bracket", "leftbracket"]
    case "]": ["bracket", "rightbracket"]
    case ",": ["comma"]
    case ".": ["period", "dot"]
    case "+", "=": ["plus", "equals"]
    case "-": ["minus", "dash"]
    default: []
    }
}

/// Keys of Vim mode and what they do.
struct VimGroup: Identifiable, Sendable {
    let title: String
    let rows: [ShortcutEntry]
    var id: String { title }

    init(title: String, rows: [(String, String)]) {
        self.title = title
        self.rows = rows.map { ShortcutEntry(keys: $0.0, label: $0.1) }
    }

    static let language = VimGroup(
        title: "Code",
        rows: [
            ("gd", "Go to definition"), ("gD", "Show source"), ("gh", "Functions for Expression"), ("K", "Type info"),
            ("]d  [d", "Next or previous error"), ("gl", "Show or hide the error tip"),
            ("gcc", "Comment the line"),
        ])
    static let modes = VimGroup(
        title: "Modes",
        rows: [
            ("i  a", "Insert before or after the cursor"), ("I  A", "Insert at the start or end of the line"),
            ("o  O", "New line below or above"), ("v  V  ⌃V", "Select text, lines or a block"),
            ("Esc", "Back to Normal mode"),
        ])
    static let move = VimGroup(
        title: "Move",
        rows: [
            ("h j k l", "Left, down, up, right"), ("w  b  e", "Next, previous, end of word"),
            ("0  ^  $", "Start, first character, end of line"), ("gg  G", "First or last line"),
            ("{  }", "Previous or next paragraph"), ("%", "Matching bracket"),
            ("f  t", "To or before a character that you type"), ("⌃D  ⌃U", "Half a page down or up"),
            ("⌃O  ⌃I  ⌃-  ⌃_", "Back and forward"), ("zz", "Center the line"),
        ])
    static let edit = VimGroup(
        title: "Edit",
        rows: [
            ("d  c  y", "Delete, change or copy a motion"), ("dd  cc  yy", "The same for the whole line"),
            ("x", "Delete a character"), ("p  P", "Paste after or before"), ("u  ⌃R", "Undo and redo"),
            (">>  <<", "Indent more or less"), (".", "Repeat the last change"),
        ])
    static let combine = VimGroup(
        title: "Combine",
        rows: [
            ("diw", "Delete the word"), ("ci\"", "Change the text in quotes"),
            ("yi(", "Copy the text in brackets"), ("da{", "Delete a block and its braces"),
            ("3dd", "Delete three lines"),
        ])
    static let search = VimGroup(
        title: "Search",
        rows: [
            ("/  ?", "Search forward or backward"), ("n  N", "Next or previous match"),
            ("*  #", "Next or previous use of this word"), (":%s/a/b/g", "Replace every a with b"),
            (":noh", "Clear the highlights"),
        ])

    static let leftColumn: [VimGroup] = [.language, .modes, .combine]
    static let rightColumn: [VimGroup] = [.move, .edit, .search]
    static let all: [VimGroup] = leftColumn + rightColumn
}

/// One shortcut entry displayed inside a `ShortcutCard`.
public struct ShortcutEntry: Identifiable, Hashable, Sendable {
    public let keys: String
    public let label: String
    public var id: String { "\(keys)|\(label)" }

    public init(keys: String, label: String) {
        self.keys = keys
        self.label = label
    }
}

/// A category of filtered shortcuts ready to display.
public struct ShortcutSection: Identifiable, Sendable {
    public let title: String
    public let entries: [ShortcutEntry]
    public var id: String { title }

    public init(title: String, entries: [ShortcutEntry]) {
        self.title = title
        self.entries = entries
    }
}

/// Filtered two-column Vim cheat sheet data, computed once per query.
public struct FilteredVimCheatSheet: Sendable {
    public let left: [ShortcutSection]
    public let right: [ShortcutSection]
    public let count: Int

    public init(query: ShortcutQuery) {
        func filter(_ groups: [VimGroup]) -> [ShortcutSection] {
            groups.compactMap { group in
                let rows = group.rows.filter { query.matches(category: group.title, label: $0.label, keys: $0.keys) }
                return rows.isEmpty ? nil : ShortcutSection(title: group.title, entries: rows)
            }
        }
        left = filter(VimGroup.leftColumn)
        right = filter(VimGroup.rightColumn)
        count = (left + right).reduce(0) { $0 + $1.entries.count }
    }
}

/// The keys of Vim mode, in two columns of cards.
public struct VimCheatSheet: View {
    let filtered: FilteredVimCheatSheet

    public init(query: String = "") {
        self.filtered = FilteredVimCheatSheet(query: ShortcutQuery(query))
    }

    public init(filtered: FilteredVimCheatSheet) {
        self.filtered = filtered
    }

    public nonisolated static var totalCount: Int {
        VimGroup.all.reduce(0) { $0 + $1.rows.count }
    }

    public nonisolated static func matchCount(for query: String) -> Int {
        FilteredVimCheatSheet(query: ShortcutQuery(query)).count
    }

    public var body: some View {
        HStack(alignment: .top, spacing: 18) {
            column(filtered.left)
            column(filtered.right)
        }
    }

    private func column(_ sections: [ShortcutSection]) -> some View {
        VStack(spacing: 16) {
            ForEach(sections) { section in
                ShortcutCard(title: section.title, entries: section.entries, splitModifiers: false)
            }
        }.frame(maxWidth: .infinity, alignment: .top)
    }
}

/// A category card listing shortcuts with a sky-blue header, count badge, and keycap pills.
public struct ShortcutCard: View {
    let title: String
    let entries: [ShortcutEntry]
    let splitModifiers: Bool

    public init(title: String, entries: [ShortcutEntry], splitModifiers: Bool = true) {
        self.title = title
        self.entries = entries
        self.splitModifiers = splitModifiers
    }

    public var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            HStack(spacing: 8) {
                Text(title).font(Ink.heading(15)).foregroundStyle(Ink.sky)
                Text("\(entries.count)")
                    .font(.system(size: 11.5, weight: .semibold))
                    .monospacedDigit()
                    .foregroundStyle(Ink.secondary)
                    .padding(.horizontal, 7)
                    .frame(height: 19)
                    .background(Ink.control, in: Capsule())
                Spacer()
            }
            .padding(.horizontal, 16)
            .padding(.top, 12)
            .padding(.bottom, 10)

            ForEach(Array(entries.enumerated()), id: \.element.id) { index, entry in
                if index > 0 {
                    Divider().overlay(Ink.border.opacity(0.65)).padding(.horizontal, 16)
                }
                KeyRow(label: entry.label, keys: entry.keys, splitModifiers: splitModifiers)
                    .padding(.horizontal, 16)
                    .padding(.vertical, 8)
            }
        }
        .padding(.bottom, 4)
        .background(Ink.surface, in: RoundedRectangle(cornerRadius: 12))
        .overlay(RoundedRectangle(cornerRadius: 12).strokeBorder(Ink.border, lineWidth: 1))
    }
}

/// One line of a guide to the keys.
public struct KeyRow: View {
    let label: String
    let keys: String
    let splitModifiers: Bool

    public init(label: String, keys: String, splitModifiers: Bool = true) {
        self.label = label
        self.keys = keys
        self.splitModifiers = splitModifiers
    }

    public var body: some View {
        HStack(spacing: 12) {
            Text(label)
                .font(.system(size: 13.5))
                .foregroundStyle(Ink.text)
                .lineLimit(2)
            Spacer(minLength: 8)
            if splitModifiers {
                HStack(spacing: 5) {
                    let tokens = splitShortcutTokens(keys)
                    ForEach(Array(tokens.enumerated()), id: \.offset) { index, token in
                        let isMain = index == tokens.count - 1
                        ShortcutKeyPill(text: token, accent: isMain ? Ink.amber : Ink.sky)
                    }
                }
            } else {
                HStack(spacing: 5) {
                    let parts = keys.components(separatedBy: "  ").filter { !$0.isEmpty }
                    ForEach(Array(parts.enumerated()), id: \.offset) { _, part in
                        ShortcutKeyPill(text: part, accent: Ink.amber)
                    }
                }
            }
        }
    }
}

private func splitShortcutTokens(_ keys: String) -> [String] {
    let modifiers: Set<Character> = ["⌃", "⌥", "⇧", "⌘"]
    var result: [String] = []
    var remainder = keys[...]
    while let first = remainder.first, modifiers.contains(first) {
        result.append(String(first))
        remainder = remainder.dropFirst()
    }
    if !remainder.isEmpty { result.append(String(remainder)) }
    return result.isEmpty ? [keys] : result
}

private struct ShortcutKeyPill: View {
    let text: String
    let accent: Color

    var body: some View {
        Text(text)
            .font(.system(size: text.count <= 2 ? 12.5 : 11.5, weight: .semibold, design: .monospaced))
            .foregroundStyle(Ink.text)
            .fixedSize()
            .padding(.horizontal, text.count == 1 ? 7 : 8)
            .frame(minWidth: 26, minHeight: 24)
            .background(Ink.elevated, in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(accent.opacity(0.85), lineWidth: 1.15))
            .background {
                RoundedRectangle(cornerRadius: 6)
                    .fill(accent.mix(with: .black, by: 0.6))
                    .offset(y: 2)
            }
            .padding(.bottom, 2)
    }
}
