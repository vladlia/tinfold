import AppKit
import SwiftUI

/// Keys pressed together, or text typed without a pause for another key.
public struct Keystroke: Identifiable, Equatable, Sendable {
    public enum Content: Equatable, Sendable {
        case text(String)
        case keys([String], label: String? = nil)
    }

    public let id: Int
    public var content: Content
    public var count = 1

    public init(id: Int, content: Content, count: Int = 1) {
        self.id = id
        self.content = content
        self.count = count
    }
}

extension Keystroke.Content {
    /// Names of the keys that type no visible character.
    private static let names: [String: String] = {
        var names = [
            "\r": "↩", "\u{3}": "⌤", "\t": "⇥", "\u{19}": "⇥", "\u{7f}": "⌫", "\u{1b}": "Esc", " ": "Space",
            "\u{f700}": "↑", "\u{f701}": "↓", "\u{f702}": "←", "\u{f703}": "→", "\u{f728}": "⌦",
            "\u{f729}": "Home", "\u{f72b}": "End", "\u{f72c}": "PgUp", "\u{f72d}": "PgDown",
        ]
        for number in 1...20 { names[String(UnicodeScalar(UInt16(0xf703 + number))!)] = "F\(number)" }
        return names
    }()

    public init?(event: NSEvent, label: String? = nil) {
        guard let key = event.plainKey, !key.isEmpty else { return nil }
        let modifiers = event.modifierFlags
        let name = Self.names[key]
        // AppKit gives keys such as Clear and Help a private character, which has no glyph.
        if name == nil, let scalar = key.unicodeScalars.first, 0xf700...0xf8ff ~= scalar.value { return nil }
        if name == nil || key == " ", modifiers.isDisjoint(with: [.command, .control, .option]) {
            self = .text(key == " " ? "␣" : event.characters ?? key)
        } else {
            self = .keys(modifiers.symbols + [name ?? key.uppercased()], label: label)
        }
    }
}

/// The last few keystrokes. Typed characters join, and repeated keys are counted.
public struct KeystrokeLog: Sendable {
    public static let limit = 3
    public static let textLimit = 16

    public private(set) var entries: [Keystroke] = []
    private var nextID = 0

    public init() {}

    public mutating func add(_ content: Keystroke.Content) {
        if let last = entries.indices.last {
            if case .text(let typed) = entries[last].content, case .text(let more) = content {
                entries[last].content = .text(String((typed + more).suffix(Self.textLimit)))
                return
            }
            if entries[last].content == content {
                entries[last].count += 1
                return
            }
        }
        entries = (entries + [Keystroke(id: nextID, content: content)]).suffix(Self.limit)
        nextID += 1
    }

    public mutating func clear() { entries = [] }
}

/// Resolution result for a key event in `KeystrokeDisplay`.
public struct ResolvedKeystrokeCommand: Sendable {
    public let label: String
    public let isToggle: Bool

    public init(label: String, isToggle: Bool = false) {
        self.label = label
        self.isToggle = isToggle
    }
}

/// Shows the keys pressed in a window and its sheets at the bottom of that window.
@MainActor
@Observable
public final class KeystrokeDisplay {
    @ObservationIgnored fileprivate let zoom: @MainActor () -> CGFloat
    private var height: CGFloat { 96 * zoom() }
    private static let linger = Duration.seconds(2.5)

    public private(set) var log = KeystrokeLog()
    @ObservationIgnored private weak var window: NSWindow?
    @ObservationIgnored private var monitor: Any?
    @ObservationIgnored private var panel: NSPanel?
    @ObservationIgnored private var tray: KeystrokeHostingView?
    @ObservationIgnored private var expiry: Task<Void, Never>?
    @ObservationIgnored private var lastTimestamp: TimeInterval?
    @ObservationIgnored private let resolveCommand: @MainActor (NSEvent, Bool) -> ResolvedKeystrokeCommand?
    @ObservationIgnored private let focusScope: @MainActor () -> FocusScopeOverlayView?

    public init(
        window: NSWindow,
        enabled: @escaping @MainActor () -> Bool,
        zoom: @escaping @MainActor () -> CGFloat = { 1 },
        resolveCommand: @escaping @MainActor (NSEvent, Bool) -> ResolvedKeystrokeCommand? = { _, _ in nil },
        focusScope: @escaping @MainActor () -> FocusScopeOverlayView? = { nil }
    ) {
        self.window = window
        self.zoom = zoom
        self.resolveCommand = resolveCommand
        self.focusScope = focusScope
        // A window gets no keyDown for a ⌘ shortcut, but a monitor sees every key.
        monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            if enabled() { self?.record(event) }
            return event
        }
    }

    public func record(_ event: NSEvent) {
        // WebKit sends a key that the page didn't use a second time.
        guard event.timestamp != lastTimestamp, let source = event.window, belongs(source), !source.isTypingSecret
        else { return }
        lastTimestamp = event.timestamp
        // A sheet gives these keys other meanings.
        let resolved = resolveCommand(event, source === window)
        if resolved?.isToggle == true { return }
        guard let content = Keystroke.Content(event: event, label: resolved?.label) else { return }
        log.add(content)
        updatePlacement()
        expiry?.cancel()
        expiry = Task { [weak self] in
            do { try await Task.sleep(for: Self.linger) } catch { return }
            self?.clear()
        }
    }

    public func clear() {
        expiry?.cancel()
        log.clear()
        panel?.orderOut(nil)
        if tray?.window === window { tray?.removeFromSuperview() }
    }

    /// Stops listening for good.
    public func stop() {
        clear()
        // The tray holds this display.
        tray = nil
        panel = nil
        monitor.map(NSEvent.removeMonitor)
        monitor = nil
    }

    /// Follows the window while keystrokes are shown.
    public func reposition() {
        guard let window, let panel else { return }
        let frame = window.frame
        panel.appearance = window.effectiveAppearance
        panel.setFrame(
            NSRect(x: frame.minX, y: frame.minY, width: frame.width, height: height), display: true)
    }

    private func belongs(_ source: NSWindow) -> Bool {
        source === window || source.sheetParent.map(belongs) == true
    }

    /// A floating panel would cover the reticle regardless of its layer order.
    /// Move the tray only when the scope appears or disappears.
    public func updatePlacement() {
        guard !log.entries.isEmpty, window != nil else { return }
        if tray == nil {
            tray = KeystrokeHostingView(rootView: KeystrokeTray(display: self))
            tray?.sizingOptions = []
        }
        guard let tray else { return }
        if let scope = focusScope(), scope.isScopeVisible, let parent = scope.superview {
            guard tray.superview !== parent else { return }
            panel?.orderOut(nil)
            panel?.contentView = nil
            tray.frame = NSRect(x: 0, y: 0, width: parent.bounds.width, height: height)
            tray.autoresizingMask = [.width, .maxYMargin]
            parent.addSubview(tray, positioned: .below, relativeTo: scope)
            return
        }
        if panel == nil { panel = makePanel() }
        if panel?.contentView !== tray {
            tray.removeFromSuperview()
            tray.autoresizingMask = [.width, .height]
            panel?.contentView = tray
        }
        reposition()
        panel?.orderFront(nil)
    }

    /// A panel of its own, because a sheet would cover a view in the window.
    private func makePanel() -> NSPanel {
        let panel = NSPanel(
            contentRect: .zero, styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
        panel.appearance = window?.effectiveAppearance
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = false
        panel.ignoresMouseEvents = true
        panel.level = .floating
        panel.collectionBehavior = [.fullScreenAuxiliary, .moveToActiveSpace]
        panel.hidesOnDeactivate = true
        return panel
    }
}

extension NSWindow {
    /// Whether the keys go to a password field, whose text must not appear on screen.
    fileprivate var isTypingSecret: Bool {
        firstResponder is NSSecureTextField
            || (firstResponder as? NSTextView)?.delegate is NSSecureTextField
    }
}

private final class KeystrokeHostingView: NSHostingView<KeystrokeTray> {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

private struct KeystrokeTray: View {
    let display: KeystrokeDisplay

    var body: some View {
        KeystrokeRow(entries: display.log.entries)
            .padding(.horizontal, 16)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
            .padding(.bottom, 20)
            .zoomed(by: display.zoom())
            .accessibilityHidden(true)
    }
}

/// The floating row of recent keystrokes.
public struct KeystrokeRow: View {
    private static let fill = LinearGradient(colors: [Color(hex: "252c38"), Color(hex: "141922")],
                                             startPoint: .top, endPoint: .bottom)
    private static let border = Color(hex: "495364")
    private static let divider = Color(hex: "394250")

    let entries: [Keystroke]

    public init(entries: [Keystroke]) { self.entries = entries }

    public var body: some View {
        if !entries.isEmpty {
            let shape = RoundedRectangle(cornerRadius: 14, style: .continuous)
            ViewThatFits(in: .horizontal) {
                row(entries[...], .regular)
                if entries.count > 1 { row(entries[...], .compact) }
                if entries.count > 2 { row(entries.suffix(2), .compact) }
                if entries.count > 1 { row(entries.suffix(1), .regular) }
            }
            .lineLimit(1)
            .frame(height: 50)
            .background(Self.fill, in: shape)
            .overlay(shape.strokeBorder(Self.border))
            .shadow(color: .black.opacity(0.42), radius: 9, y: 5)
        }
    }

    private func row(_ visible: ArraySlice<Keystroke>, _ spacing: KeystrokeSpacing) -> some View {
        HStack(spacing: spacing.entryGap) {
            ForEach(visible) { entry in
                if entry.id != visible.first?.id {
                    Rectangle().fill(Self.divider).frame(width: 1, height: 26)
                }
                KeystrokeView(entry: entry, newest: entry.id == visible.last?.id, spacing: spacing)
            }
        }
        .padding(.horizontal, spacing.trayInset)
    }
}

private struct KeystrokeSpacing {
    let entryGap, trayInset, keyGap, keyInset, keyWidth: CGFloat
    let historyTextWidth: CGFloat?

    static let regular = Self(entryGap: 12, trayInset: 15, keyGap: 5, keyInset: 7, keyWidth: 32, historyTextWidth: nil)
    static let compact = Self(entryGap: 8, trayInset: 11, keyGap: 3, keyInset: 5, keyWidth: 28, historyTextWidth: 108)
}

private struct KeystrokeView: View {
    private static let bright = Color(hex: "f4f0e7")
    private static let muted = Color(hex: "a5afbf")
    private static let badge = Color(hex: "313947")

    let entry: Keystroke
    let newest: Bool
    let spacing: KeystrokeSpacing

    var body: some View {
        HStack(spacing: 6) {
            switch entry.content {
            case .text(let text):
                Text(text).font(.system(size: 15, weight: .medium, design: .monospaced))
                    .foregroundStyle(newest ? Self.bright : Self.muted)
                    .truncationMode(.head)
                    .frame(maxWidth: newest ? nil : spacing.historyTextWidth, alignment: .leading)
            case .keys(let keys, let label):
                HStack(spacing: spacing.keyGap) {
                    ForEach(keys.indices, id: \.self) { index in
                        let activeFinish: KeyView.Finish = index == keys.count - 1 ? .primary : .modifier
                        KeyView(key: keys[index], finish: newest ? activeFinish : .history, spacing: spacing)
                    }
                    if entry.count > 1 {
                        Text("×\(entry.count)")
                            .font(.system(size: 11, weight: .semibold)).monospacedDigit()
                            .foregroundStyle(newest ? Self.bright : Self.muted)
                            .padding(.horizontal, 6).frame(height: 18)
                            .background(Self.badge, in: Capsule())
                    }
                }
                .fixedSize()
                if newest, let label {
                    Text(label).font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(Self.bright).padding(.leading, 6)
                }
            }
        }
    }
}

/// The face sits one lip above the base, like a physical keycap.
private struct KeyView: View {
    struct Finish {
        let face: LinearGradient
        let rim: Color
        let lip: Color
        let glyph: Color

        static let history = Finish(top: "343d4b", bottom: "252d39", rim: "515c6d", lip: "18202b", glyph: "c9d1df")
        static let modifier = Finish(top: "334255", bottom: "222d3e", rim: "6e8eb4", lip: "384d69", glyph: "e0e8f4")
        static let primary = Finish(top: "ffc96a", bottom: "e9a336", rim: "ffd789", lip: "9a611e", glyph: "281b0e")

        private init(top: String, bottom: String, rim: String, lip: String, glyph: String) {
            face = LinearGradient(colors: [Color(hex: top), Color(hex: bottom)], startPoint: .top, endPoint: .bottom)
            self.rim = Color(hex: rim)
            self.lip = Color(hex: lip)
            self.glyph = Color(hex: glyph)
        }
    }

    let key: String
    let finish: Finish
    let spacing: KeystrokeSpacing

    var body: some View {
        let shape = RoundedRectangle(cornerRadius: 8, style: .continuous)
        Text(key)
            .font(.system(size: key.count == 1 ? 16 : 12, weight: .semibold))
            .foregroundStyle(finish.glyph)
            .padding(.horizontal, spacing.keyInset).frame(minWidth: spacing.keyWidth).frame(height: 27)
            .background(finish.face, in: shape)
            .overlay(shape.strokeBorder(finish.rim))
            .background { shape.fill(finish.lip).offset(y: 2) }
            .padding(.bottom, 2)
    }
}
