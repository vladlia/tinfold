import AppKit

extension NSEvent.ModifierFlags {
    /// The held modifier keys, in the order ⌃⌥⇧⌘.
    public var symbols: [String] {
        let symbols: [(Self, String)] = [(.control, "⌃"), (.option, "⌥"), (.shift, "⇧"), (.command, "⌘")]
        return symbols.filter { contains($0.0) }.map(\.1)
    }
}

extension NSEvent {
    /// The character of a key event's key without modifiers.
    public var plainKey: String? {
        // Page and arrow keys have no plain character, only a special key.
        specialKey.map { String($0.unicodeScalar) } ?? characters(byApplyingModifiers: [])
    }
}

/// A command whose raw value is its shortcut, such as `⇧⌘P`. Modifiers come in the order ⌃⌥⇧⌘.
public protocol Shortcut: RawRepresentable where RawValue == String {
    var label: String { get }
}

extension Shortcut {
    /// Keys whose symbol differs from the character they type.
    public static var namedKeys: [(symbol: String, character: String)] {
        [("↩", "\r"), ("⇞", "\u{F72C}"), ("⇟", "\u{F72D}"), ("↑", "\u{F700}"), ("↓", "\u{F701}")]
    }

    public init?(event: NSEvent) {
        var modifiers = event.modifierFlags.intersection([.command, .option, .control, .shift])
        guard modifiers.contains(.command),
            let key = event.plainKey?.uppercased()
        else { return nil }
        // Typing + may need Shift.
        if key == "=" || key == "+" || event.charactersIgnoringModifiers == "+" {
            modifiers.remove(.shift)
            self.init(rawValue: modifiers.symbols.joined() + "=")
            return
        }
        // Use the unmodified key so Shift and Option don't turn brackets into other characters.
        let symbol = Self.namedKeys.first { $0.character == key }?.symbol ?? key
        self.init(rawValue: modifiers.symbols.joined() + symbol)
    }

    /// The shortcut as shown in tabs, buttons, hints and the guide.
    public var keys: String {
        [("⇞", "PgUp"), ("⇟", "PgDown"), ("=", "+")].reduce(rawValue) {
            $0.replacingOccurrences(of: $1.0, with: $1.1)
        }
    }
    public var hint: String { hint(for: label) }
    public func hint(for action: String) -> String { "\(action) (\(keys))" }
}
