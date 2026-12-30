import AppKit
import SwiftUI

/// Searchable two-column keyboard shortcuts and Vim reference sheet shared by TinStudy and TinCode.
public struct ShortcutGuideView: View {
    @Environment(\.interfaceScale) private var scale
    @Environment(\.dismiss) private var dismiss
    @State private var showingVim: Bool
    @State private var query = ""
    @FocusState private var searchFocused: Bool

    let leftSections: [ShortcutSection]
    let rightSections: [ShortcutSection]
    let extraVimLeft: [ShortcutSection]
    let extraVimRight: [ShortcutSection]
    let shortcutsFooter: String
    let vimFooter: String
    let showsModeToggle: Bool
    let onDismiss: (() -> Void)?

    public init(
        leftSections: [ShortcutSection],
        rightSections: [ShortcutSection],
        extraVimLeft: [ShortcutSection] = [],
        extraVimRight: [ShortcutSection] = [],
        shortcutsFooter: String,
        vimFooter: String,
        showingVim: Bool = false,
        showsModeToggle: Bool = true,
        onDismiss: (() -> Void)? = nil
    ) {
        self.leftSections = leftSections
        self.rightSections = rightSections
        self.extraVimLeft = extraVimLeft
        self.extraVimRight = extraVimRight
        self.shortcutsFooter = shortcutsFooter
        self.vimFooter = vimFooter
        self.showsModeToggle = showsModeToggle
        self.onDismiss = onDismiss
        _showingVim = State(initialValue: showingVim)
    }

    private var totalShortcuts: Int {
        (leftSections + rightSections).reduce(0) { $0 + $1.entries.count }
    }

    private var totalVim: Int {
        VimCheatSheet.totalCount + (extraVimLeft + extraVimRight).reduce(0) { $0 + $1.entries.count }
    }

    public var body: some View {
        let parsed = ShortcutQuery(query)
        let leftShortcuts = filter(leftSections, by: parsed)
        let rightShortcuts = filter(rightSections, by: parsed)
        let shortcutCount = (leftShortcuts + rightShortcuts).reduce(0) { $0 + $1.entries.count }
        let baseVim = FilteredVimCheatSheet(query: parsed)
        let vimLeft = filter(extraVimLeft, by: parsed) + baseVim.left
        let vimRight = filter(extraVimRight, by: parsed) + baseVim.right
        let vimCount = (vimLeft + vimRight).reduce(0) { $0 + $1.entries.count }
        let size = sheetSize()

        VStack(alignment: .leading, spacing: 16) {
            header
            searchBar
            ScrollView {
                Group {
                    if showingVim {
                        if vimCount == 0 {
                            emptyState(otherCount: shortcutCount, otherTitle: "Shortcuts")
                        } else {
                            HStack(alignment: .top, spacing: 18) {
                                column(vimLeft, splitModifiers: false)
                                column(vimRight, splitModifiers: false)
                            }
                        }
                    } else if shortcutCount == 0 {
                        emptyState(otherCount: vimCount, otherTitle: "Vim")
                    } else {
                        HStack(alignment: .top, spacing: 18) {
                            column(leftShortcuts, splitModifiers: true)
                            column(rightShortcuts, splitModifiers: true)
                        }
                    }
                }.padding(.trailing, 4)
                    .background(GuidePaging())
            }
            footer(
                shown: showingVim ? vimCount : shortcutCount,
                total: showingVim ? totalVim : totalShortcuts,
                isFiltered: !parsed.isEmpty)
        }
        .padding(24)
        .frame(width: size.width, height: size.height)
        .onAppear { searchFocused = true }
        .onExitCommand { handleEscape() }
        .background {
            shortcutTrigger(.guideSearch) { searchFocused = true }
            shortcutTrigger(.done) { handleEscape() }
        }
    }

    private func close() {
        if let onDismiss { onDismiss() } else { dismiss() }
    }

    private func handleEscape() {
        if query.isEmpty { close() } else { query = "" }
    }

    private func sheetSize() -> CGSize {
        let visible = NSScreen.main?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1280, height: 800)
        return CGSize(
            width: min(960, max(740, visible.width - 80) / scale),
            height: min(740, max(540, floor(visible.height * 0.82)) / scale))
    }

    private func shortcutTrigger(_ command: SheetCommand, action: @escaping () -> Void) -> some View {
        Button("", action: action)
            .keyboardShortcut(command.shortcut)
            .opacity(0)
            .frame(width: 0, height: 0)
            .allowsHitTesting(false)
            .accessibilityHidden(true)
    }

    private var header: some View {
        HStack(spacing: 12) {
            Text(showingVim ? "Vim mode" : "Keyboard shortcuts").font(Ink.heading(24))
            Spacer()
            if showsModeToggle { modeToggle }
            Button { close() } label: {
                HStack(spacing: 7) {
                    Text("Done").font(.system(size: 13, weight: .medium)).foregroundStyle(Ink.text)
                    Keycap(command: .done)
                }
                .padding(.horizontal, 12)
                .frame(height: 32)
                .background(Ink.surface, in: RoundedRectangle(cornerRadius: 8))
                .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(Ink.border))
            }
            .buttonStyle(.plain)
        }
    }

    private var modeToggle: some View {
        HStack(spacing: 4) {
            modeSegment(title: "Shortcuts", active: !showingVim) { showingVim = false }
            modeSegment(title: "Vim", active: showingVim) { showingVim = true }
        }
        .padding(3)
        .background(Ink.surface, in: RoundedRectangle(cornerRadius: 9))
        .overlay(RoundedRectangle(cornerRadius: 9).strokeBorder(Ink.border))
    }

    @ViewBuilder
    private func modeSegment(title: String, active: Bool, action: @escaping () -> Void) -> some View {
        let button = Button(action: action) {
            HStack(spacing: 6) {
                Text(title)
                    .font(.system(size: 13, weight: active ? .semibold : .medium))
                    .foregroundStyle(active ? Ink.canvas : Ink.text)
                if !active {
                    Keycap(command: .guideOtherKeys)
                }
            }
            .padding(.horizontal, 12)
            .frame(height: 26)
            .background(active ? Ink.sky : .clear, in: RoundedRectangle(cornerRadius: 6))
            .contentShape(RoundedRectangle(cornerRadius: 6))
        }
        .buttonStyle(.plain)
        if active {
            button
        } else {
            button.keyboardShortcut(SheetCommand.guideOtherKeys.shortcut)
        }
    }

    private var searchBar: some View {
        HStack(spacing: 10) {
            Image(systemName: "magnifyingglass")
                .font(.system(size: 14, weight: .medium))
                .foregroundStyle(searchFocused ? Ink.sky : Ink.secondary)
            TextField("Search shortcuts, commands, or keys...", text: $query)
                .textFieldStyle(.plain)
                .font(.system(size: 14))
                .focused($searchFocused)
            if !query.isEmpty {
                Button { query = "" } label: {
                    Image(systemName: "xmark.circle.fill")
                        .font(.system(size: 14))
                        .foregroundStyle(Ink.secondary)
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Clear search")
            }
            Keycap(command: .guideSearch)
        }
        .padding(.horizontal, 14)
        .frame(height: 40)
        .background(Ink.control, in: RoundedRectangle(cornerRadius: 10))
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .strokeBorder(searchFocused ? Ink.sky.opacity(0.65) : Ink.border, lineWidth: 1)
        )
    }

    private func column(_ sections: [ShortcutSection], splitModifiers: Bool) -> some View {
        VStack(spacing: 16) {
            ForEach(sections) { section in
                ShortcutCard(title: section.title, entries: section.entries, splitModifiers: splitModifiers)
            }
        }.frame(maxWidth: .infinity, alignment: .top)
    }

    private func emptyState(otherCount: Int, otherTitle: String) -> some View {
        VStack(spacing: 12) {
            Image(systemName: "magnifyingglass")
                .font(.system(size: 26))
                .foregroundStyle(Ink.secondary)
            Text("No matching shortcuts for \"\(query)\"")
                .font(Ink.heading(16))
                .foregroundStyle(Ink.text)
            HStack(spacing: 10) {
                Button("Clear search") { query = "" }
                    .font(.system(size: 13, weight: .medium))
                    .foregroundStyle(Ink.text)
                    .padding(.horizontal, 12)
                    .frame(height: 28)
                    .background(Ink.control, in: RoundedRectangle(cornerRadius: 7))
                    .overlay(RoundedRectangle(cornerRadius: 7).strokeBorder(Ink.border))
                    .buttonStyle(.plain)
                if showsModeToggle, otherCount > 0 {
                    Button("Show \(otherCount) in \(otherTitle)") { showingVim.toggle() }
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(Ink.canvas)
                        .padding(.horizontal, 12)
                        .frame(height: 28)
                        .background(Ink.sky, in: RoundedRectangle(cornerRadius: 7))
                        .buttonStyle(.plain)
                }
            }
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 64)
    }

    private func footer(shown: Int, total: Int, isFiltered: Bool) -> some View {
        HStack {
            Text(showingVim ? vimFooter : shortcutsFooter)
                .font(.system(size: 12.5))
                .foregroundStyle(Ink.secondary)
            Spacer()
            Keycap(keys: "PgUp / PgDn")
            Text(isFiltered ? "\(shown) of \(total) shortcuts" : "\(total) shortcuts")
                .font(.system(size: 12.5, weight: .medium))
                .monospacedDigit()
                .foregroundStyle(Ink.secondary)
        }
    }

    private func filter(_ sections: [ShortcutSection], by parsed: ShortcutQuery) -> [ShortcutSection] {
        sections.compactMap { section in
            let entries = section.entries.filter {
                parsed.matches(category: section.title, label: $0.label, keys: $0.keys)
            }
            return entries.isEmpty ? nil : ShortcutSection(title: section.title, entries: entries)
        }
    }
}

extension SheetCommand {
    fileprivate static let guideOtherKeys = SheetCommand("k", modifiers: .command)
    fileprivate static let guideSearch = SheetCommand("f", modifiers: .command)
}

/// The search field consumes page keys before SwiftUI shortcuts can handle them.
private struct GuidePaging: NSViewRepresentable {
    func makeNSView(context: Context) -> Anchor { Anchor() }
    func updateNSView(_ view: Anchor, context: Context) {}

    final class Anchor: NSView {
        private var monitor: Any?

        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            if let monitor { NSEvent.removeMonitor(monitor) }
            monitor = nil
            guard window != nil else { return }
            monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
                guard let key = event.specialKey, key == .pageUp || key == .pageDown,
                    event.modifierFlags.isDisjoint(with: [.command, .option, .control, .shift]) else { return event }
                let number = event.windowNumber, down = key == .pageDown
                let handled = MainActor.assumeIsolated {
                    guard let self, self.window?.windowNumber == number, let scroll = self.enclosingScrollView else {
                        return false
                    }
                    if down { scroll.pageDown(nil) } else { scroll.pageUp(nil) }
                    return true
                }
                return handled ? nil : event
            }
        }
    }
}

/// Floating hotkey HUD toggled by double-tapping Control (⌃+⌃), showing only the active mode's hotkeys.
@MainActor
public final class FloatingHotkeysPanel {
    private var panel: NSPanel?
    private var monitor: Any?
    private var closeObserver: NSObjectProtocol?
    private var controlTracker = DoubleControlTapTracker()
    public var isVisible: Bool { panel?.isVisible == true }

    public init() {}

    public func toggle(relativeTo window: NSWindow, content: () -> some View) {
        if isVisible {
            close()
        } else {
            show(relativeTo: window, content: content())
        }
    }

    public func show(relativeTo window: NSWindow, content: some View) {
        close()
        let guide = content.foregroundStyle(Ink.text).background(Ink.canvas)
            .fixedSize()
            .onGeometryChange(for: CGSize.self) { $0.size } action: { [weak self] size in
                self?.panel?.setContentSize(size)
            }
        let hosting = NSHostingController(rootView: guide)
        let size = hosting.view.fittingSize
        let panel = NSPanel(
            contentRect: NSRect(origin: .zero, size: size),
            styleMask: [.titled, .closable, .fullSizeContentView],
            backing: .buffered, defer: false)
        panel.titleVisibility = .hidden
        panel.titlebarAppearsTransparent = true
        panel.isFloatingPanel = true
        panel.level = .floating
        panel.hidesOnDeactivate = true
        panel.isMovableByWindowBackground = true
        panel.appearance = window.effectiveAppearance
        panel.backgroundColor = NSColor(Ink.canvas)
        panel.contentViewController = hosting
        panel.setContentSize(size)
        let origin = NSPoint(
            x: window.frame.midX - size.width / 2,
            y: window.frame.midY - size.height / 2)
        panel.setFrameOrigin(origin)
        panel.makeKeyAndOrderFront(nil)
        self.panel = panel
        closeObserver = NotificationCenter.default.addObserver(
            forName: NSWindow.willCloseNotification, object: panel, queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in self?.close() }
        }
        controlTracker.reset()
        monitor = NSEvent.addLocalMonitorForEvents(matching: [.flagsChanged, .keyDown]) { [weak self, weak panel] event in
            guard let self, let panel, event.window === panel else { return event }
            if event.type == .keyDown {
                self.controlTracker.keyDown()
                return event
            }
            let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
            let controlPressed = flags.contains(.control)
            let otherModifiers = !flags.subtracting([.control, .capsLock, .numericPad, .function]).isEmpty
            if self.controlTracker.flagsChanged(
                controlPressed: controlPressed, otherModifiers: otherModifiers, timestamp: event.timestamp)
            {
                self.close()
            }
            return event
        }
    }

    public func close() {
        if let closeObserver { NotificationCenter.default.removeObserver(closeObserver) }
        closeObserver = nil
        monitor.map(NSEvent.removeMonitor)
        monitor = nil
        controlTracker.reset()
        let current = panel
        panel = nil
        current?.orderOut(nil)
        current?.contentViewController = nil
    }
}
