import SwiftUI

extension EnvironmentValues {
    /// False when the option is off or the controls have no room for shortcuts.
    @Entry public var showsHotKeys = true
}

/// A shortcut beside a button's title or icon.
public struct Keycap: View {
    let keys: String
    let plain: Bool
    @Environment(\.showsHotKeys) private var shown

    public init(keys: String, plain: Bool = false) {
        self.keys = keys
        self.plain = plain
    }

    public init(command: SheetCommand) { self.init(keys: command.keys) }

    public var body: some View {
        if shown {
            if plain {
                Text(keys).opacity(0.65).fixedSize().accessibilityHidden(true)
            } else {
                Text(keys)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(Ink.secondary)
                    .fixedSize()
                    .padding(.horizontal, 5).frame(height: 17)
                    .background(Ink.control, in: RoundedRectangle(cornerRadius: 4))
                    .overlay(RoundedRectangle(cornerRadius: 4).stroke(Ink.border))
                    .accessibilityHidden(true)
            }
        }
    }
}

/// Drops the keycaps when the content is too wide with them.
public struct FittingKeycaps<Content: View>: View {
    let content: Content

    public init(@ViewBuilder content: () -> Content) { self.content = content() }

    public var body: some View {
        ViewThatFits(in: .horizontal) {
            content
            content.environment(\.showsHotKeys, false)
        }
    }
}

/// A shortcut that works only inside a sheet. Apps add their own.
public struct SheetCommand: Sendable {
    public let shortcut: KeyboardShortcut

    public init(_ key: KeyEquivalent, modifiers: EventModifiers) {
        shortcut = KeyboardShortcut(key, modifiers: modifiers)
    }

    public static let done = SheetCommand(.escape, modifiers: [])
    public static let copy = SheetCommand("c", modifiers: [.command, .shift])
    public static let back = SheetCommand("[", modifiers: .command)
    public static let forward = SheetCommand("]", modifiers: .command)
    static let open = SheetCommand(.return, modifiers: .command)
    public static let module = SheetCommand("m", modifiers: [.command, .shift])

    var keys: String {
        let key =
            switch shortcut.key {
            case .escape: "Esc"
            case .return: "↩"
            case .delete: "⌫"
            default: String(shortcut.key.character).uppercased()
            }
        let symbols: [(EventModifiers, String)] = [(.control, "⌃"), (.option, "⌥"), (.shift, "⇧"), (.command, "⌘")]
        return symbols.filter { shortcut.modifiers.contains($0.0) }.map(\.1).joined() + key
    }
}

public struct SheetButton: View {
    let title: String
    let command: SheetCommand
    let role: ButtonRole?
    let action: () -> Void

    public init(title: String, command: SheetCommand, role: ButtonRole? = nil, action: @escaping () -> Void) {
        self.title = title
        self.command = command
        self.role = role
        self.action = action
    }

    public var body: some View {
        Button(role: role, action: action) {
            HStack(spacing: 6) {
                Text(title)
                Keycap(command: command)
            }.fixedSize()
        }.keyboardShortcut(command.shortcut)
    }
}
