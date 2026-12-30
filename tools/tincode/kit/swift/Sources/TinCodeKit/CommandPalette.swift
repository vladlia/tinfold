import SwiftUI

public struct CommandPalette<Command: Shortcut & CaseIterable & Hashable>: View {
    private let opener: Command
    private let icon: (Command) -> String
    private let enabled: (Command) -> Bool
    private let dismiss: () -> Void
    private let perform: (Command) -> Void
    @State private var query = ""
    @State private var selection: Command?

    public init(
        _ opener: Command, icon: @escaping (Command) -> String, enabled: @escaping (Command) -> Bool,
        dismiss: @escaping () -> Void, run: @escaping (Command) -> Void
    ) {
        self.opener = opener
        self.icon = icon
        self.enabled = enabled
        self.dismiss = dismiss
        self.perform = run
    }

    public var body: some View {
        GeometryReader { frame in
            DismissalBackdrop(opacity: 0.23, dismiss: dismiss)
            panel(height: min(340, frame.size.height * 0.5))
                .frame(maxWidth: 560)
                .background(Ink.surface, in: RoundedRectangle(cornerRadius: 14))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(Ink.stroke))
                .shadow(color: .black.opacity(0.45), radius: 20, y: 9)
                .padding(.horizontal, 16)
                .frame(maxWidth: .infinity)
                .padding(.top, max(16, min(frame.size.height * 0.19, frame.size.height * 0.5 - 146)))
        }
        .foregroundStyle(Ink.text)
        .onExitCommand(perform: dismiss)
    }

    private func panel(height: CGFloat) -> some View {
        let searched = query
        let matches = results()
        let available = matches.map(\.command).filter(enabled)
        let current = selected(in: available)
        // A key can arrive before SwiftUI redraws after the last edit.
        func commands() -> [Command] {
            query == searched ? available : results().map(\.command).filter(enabled)
        }
        return VStack(spacing: 0) {
            HStack {
                Image(systemName: "command").foregroundStyle(Ink.secondary)
                Text(opener.label).font(.system(size: 16, weight: .semibold))
                Spacer()
                Keycap(keys: opener.keys)
            }.padding(.horizontal, 16).frame(height: 44)
            HStack {
                Image(systemName: "magnifyingglass")
                PaletteField(
                    query: Binding(get: { query }, set: updateQuery),
                    move: { step($0, commands()) },
                    submit: { if let command = selected(in: commands()) { run(command) } },
                    dismiss: dismiss)
                if !query.isEmpty {
                    Button { updateQuery("") } label: { Image(systemName: "xmark.circle.fill") }
                        .buttonStyle(.plain).foregroundStyle(Ink.secondary).accessibilityLabel("Clear search")
                }
            }
            .font(.system(size: 16)).padding(.horizontal, 12).frame(height: 38)
            .background(Ink.canvas, in: RoundedRectangle(cornerRadius: 8))
            .overlay(RoundedRectangle(cornerRadius: 8).stroke(Ink.sky, lineWidth: 1.5))
            .padding(.horizontal, 12)
            if matches.isEmpty {
                Text("No matching commands").foregroundStyle(Ink.secondary).padding()
            } else {
                ScrollViewReader { scroll in
                    ScrollView {
                        LazyVStack(spacing: 0) {
                            ForEach(matches, id: \.command) { match in
                                row(match, selected: current == match.command)
                                    .disabled(!available.contains(match.command))
                            }
                        }
                    }
                    .frame(height: min(height, CGFloat(matches.count) * 34))
                    .onChange(of: current) { _, command in if let command { scroll.scrollTo(command) } }
                    .onChange(of: query) {
                        if let target = current ?? matches.first?.command { scroll.scrollTo(target, anchor: .top) }
                    }
                }.padding(8)
            }
            Divider().overlay(Ink.border).padding(.horizontal, 12)
            HStack(spacing: 20) {
                Text("↑ ↓  Navigate")
                Text("↩  Run")
                Text("esc  Close")
                Spacer()
            }.font(.system(size: 12)).foregroundStyle(Ink.secondary).padding(.horizontal, 16).frame(height: 36)
        }
    }

    private func run(_ command: Command) {
        guard enabled(command) else { return }
        perform(command)
    }

    private func results() -> [CommandMatch<Command>] {
        CommandMatch.search(query, in: Command.allCases.filter { $0 != opener })
    }

    private func updateQuery(_ text: String) {
        query = text
        selection = nil
    }

    private func selected(in available: [Command]) -> Command? {
        selection.flatMap { available.contains($0) ? $0 : nil } ?? available.first
    }

    private func step(_ delta: Int, _ available: [Command]) {
        if let current = selected(in: available), let i = available.firstIndex(of: current) {
            selection = available[(i + delta + available.count) % available.count]
        }
    }

    private func row(_ match: CommandMatch<Command>, selected: Bool) -> some View {
        let command = match.command
        var label = AttributedString(command.label)
        for offset in match.positions {
            let i = label.characters.index(label.startIndex, offsetBy: offset)
            let range = i..<label.characters.index(after: i)
            label[range].foregroundColor = Ink.sky
            label[range].font = .system(size: 15, weight: .semibold)
        }
        return Button { run(command) } label: {
            HStack(spacing: 12) {
                Image(systemName: icon(command)).frame(width: 18)
                Text(label).lineLimit(1)
                Spacer()
                if !command.keys.isEmpty { Keycap(keys: command.keys) }
            }
            .font(.system(size: 15)).padding(.horizontal, 12).frame(height: 34)
            .background(selected ? Color.blue.opacity(0.25) : .clear, in: RoundedRectangle(cornerRadius: 7))
            .contentShape(Rectangle())
        }.buttonStyle(.plain)
            .accessibilityAddTraits(selected ? .isSelected : [])
    }
}

/// Full-window AppKit backdrop that dismisses floating overlays on any outside click.
public struct DismissalBackdrop: NSViewRepresentable {
    let opacity: Double
    let dismiss: () -> Void

    public init(opacity: Double = 0.2, dismiss: @escaping () -> Void) {
        self.opacity = opacity
        self.dismiss = dismiss
    }

    public func makeNSView(context: Context) -> BackdropView {
        let view = BackdropView()
        view.wantsLayer = true
        view.layer?.backgroundColor = NSColor.black.withAlphaComponent(opacity).cgColor
        view.dismiss = dismiss
        return view
    }

    public func updateNSView(_ view: BackdropView, context: Context) {
        view.layer?.backgroundColor = NSColor.black.withAlphaComponent(opacity).cgColor
        view.dismiss = dismiss
    }

    public static func dismantleNSView(_ view: BackdropView, coordinator: ()) {
        view.removeMonitor()
    }

    public final class BackdropView: NSView {
        var dismiss: (() -> Void)?
        private var monitor: Any?

        public override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
        public override func mouseDown(with event: NSEvent) { dismiss?() }
        public override func rightMouseDown(with event: NSEvent) { dismiss?() }

        public override func viewWillMove(toWindow newWindow: NSWindow?) {
            if newWindow == nil { removeMonitor() }
            super.viewWillMove(toWindow: newWindow)
        }

        public override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            removeMonitor()
            guard window != nil else { return }
            monitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] event in
                guard let self, let win = self.window, event.window === win else { return event }
                let point = self.convert(event.locationInWindow, from: nil)
                guard self.bounds.contains(point) else { return event }
                if let hit = win.contentView?.hitTest(event.locationInWindow),
                    hit !== self, !self.isDescendant(of: hit), hit.frame.width < win.frame.width * 0.9
                {
                    return event
                }
                self.dismiss?()
                return nil
            }
        }

        func removeMonitor() {
            if let monitor { NSEvent.removeMonitor(monitor) }
            monitor = nil
        }
    }
}

/// The macOS field editor consumes arrow keys before SwiftUI sees them.
private struct PaletteField: NSViewRepresentable {
    @Binding var query: String
    let move: (Int) -> Void
    let submit: () -> Void
    let dismiss: () -> Void

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    func makeNSView(context: Context) -> NSTextField {
        let field = NSTextField()
        field.isBordered = false
        field.drawsBackground = false
        field.focusRingType = .none
        field.placeholderString = "Search commands"
        field.font = .systemFont(ofSize: 16)
        field.textColor = NSColor(Ink.text)
        field.delegate = context.coordinator
        context.coordinator.watchArrows(in: field)
        field.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        DispatchQueue.main.async { field.window?.makeFirstResponder(field) }
        return field
    }

    func updateNSView(_ field: NSTextField, context: Context) {
        context.coordinator.parent = self
        if field.stringValue != query { field.stringValue = query }
    }

    static func dismantleNSView(_ field: NSTextField, coordinator: Coordinator) {
        if let monitor = coordinator.monitor { NSEvent.removeMonitor(monitor) }
    }

    @MainActor final class Coordinator: NSObject, NSTextFieldDelegate {
        var monitor: Any?
        var parent: PaletteField
        init(_ parent: PaletteField) { self.parent = parent }

        // After typing, the field editor can consume arrows before doCommandBy.
        func watchArrows(in field: NSTextField) {
            monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self, weak field] event in
                guard let key = event.specialKey, key == .upArrow || key == .downArrow,
                    event.modifierFlags.isDisjoint(with: [.command, .option, .control, .shift]) else { return event }
                let number = event.windowNumber, delta = key == .downArrow ? 1 : -1
                let handled = MainActor.assumeIsolated {
                    guard let self, let field, let window = field.window, window.windowNumber == number,
                        let editor = field.currentEditor() as? NSTextView, window.firstResponder === editor,
                        !editor.hasMarkedText() else { return false }
                    self.parent.move(delta)
                    return true
                }
                return handled ? nil : event
            }
        }

        func controlTextDidChange(_ notification: Notification) {
            if let field = notification.object as? NSTextField { parent.query = field.stringValue }
        }

        func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
            guard !textView.hasMarkedText() else { return false }
            switch selector {
            case #selector(NSResponder.moveDown(_:)): parent.move(1)
            case #selector(NSResponder.moveUp(_:)): parent.move(-1)
            case #selector(NSResponder.insertNewline(_:)): parent.submit()
            case #selector(NSResponder.cancelOperation(_:)): parent.dismiss()
            default: return false
            }
            return true
        }
    }
}
