import AppKit
import SwiftUI
import TinCodeCore
import TinCodeKit

/// The menus see a shortcut before the web view does, which has its own use for some of them.
/// Also drives the double-Shift focus reticle and double-Control floating hotkey HUD.
private final class ShortcutWindow: NSWindow {
    weak var focusScope: FocusScopeOverlayView?
    var onDoubleControl: (() -> Void)?
    var onCommand: ((AppCommand) -> Bool)?
    private var shiftTracker = DoubleShiftTracker()
    private var controlTracker = DoubleControlTapTracker()

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        // Match via Shortcut(event:) first so shifted punctuation (⇧⌘/, ⇧⌘., ⇧⌘[, ⇧⌘])
        // uses the unshifted physical key rather than macOS's shifted charactersIgnoringModifiers ("?", ">", "{", "}").
        if attachedSheet == nil, let command = AppCommand(event: event), !command.isForTree {
            _ = onCommand?(command)
            return true
        }
        return NSApp.mainMenu?.performKeyEquivalent(with: event) == true || super.performKeyEquivalent(with: event)
    }

    override func sendEvent(_ event: NSEvent) {
        focusScope?.handle(event, tracker: &shiftTracker, in: self)
        switch event.type {
        case .flagsChanged:
            let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
            let controlPressed = flags.contains(.control)
            let otherModifiers = !flags.subtracting([.control, .capsLock, .numericPad, .function]).isEmpty
            if controlTracker.flagsChanged(
                controlPressed: controlPressed, otherModifiers: otherModifiers, timestamp: event.timestamp)
            {
                onDoubleControl?()
            }
        case .keyDown:
            controlTracker.keyDown()
        default:
            break
        }
        super.sendEvent(event)
    }

    override func resignKey() {
        clearOverlays()
        super.resignKey()
    }

    func clearOverlays() {
        shiftTracker.reset()
        controlTracker.reset()
        focusScope?.setActive(false, at: .zero)
    }
}

@MainActor final class WorkspaceWindow: NSWindowController, NSWindowDelegate, NSMenuItemValidation {
    let model: WindowModel
    let keystrokes: KeystrokeDisplay
    let floatingHotkeys = FloatingHotkeysPanel()
    private let app: Workspaces
    private var isClosing = false

    init(_ workspace: Workspace, app: Workspaces) {
        self.app = app
        model = WindowModel(workspace: workspace, settings: app.settings)
        let window = ShortcutWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1100, height: 760),
            styleMask: [.titled, .closable, .miniaturizable, .resizable], backing: .buffered, defer: false)
        keystrokes = KeystrokeDisplay(
            window: window,
            enabled: { [weak settings = app.settings] in settings?.showKeystrokes == true },
            zoom: { [settings = app.settings] in settings.zoom },
            resolveCommand: { event, isMain in
                guard isMain, let command = AppCommand(event: event) else { return nil }
                return ResolvedKeystrokeCommand(label: command.label, isToggle: command == .keystrokes)
            },
            focusScope: { [weak window] in window?.focusScope })
        super.init(window: window)
        window.isReleasedWhenClosed = false
        window.tabbingMode = .disallowed
        window.backgroundColor = NSColor(Ink.surface)
        window.acceptsMouseMovedEvents = true
        let container = NSView(frame: window.contentRect(forFrameRect: window.frame))
        container.autoresizingMask = [.width, .height]
        let content = NSHostingView(rootView: WorkspaceView(model: model))
        content.frame = container.bounds
        content.autoresizingMask = [.width, .height]
        container.addSubview(content)
        let focusScope = FocusScopeOverlayView(frame: container.bounds)
        focusScope.autoresizingMask = [.width, .height]
        container.addSubview(focusScope)
        window.contentView = container
        container.layoutSubtreeIfNeeded()
        window.focusScope = focusScope
        window.onDoubleControl = { [weak self] in self?.toggleFloatingHotkeys() }
        window.onCommand = { [weak self] command in self?.handleShortcut(command) ?? false }
        focusScope.visibilityChanged = { [weak keystrokes] in keystrokes?.updatePlacement() }
        window.center()
        if let frame = workspace.frame.map(NSRectFromString), Self.isReachable(frame) {
            window.setFrame(frame, display: false)
        } else if let front = NSApp.mainWindow {
            window.setFrameTopLeftPoint(front.cascadeTopLeft(from: .zero))
        }
        fitWorkspace()
        workspace.frame = NSStringFromRect(window.frame)
        window.delegate = self
        model.ask = { [weak self] in await self?.ask($0) ?? .cancel }
        model.workspace.languages.start { [weak self] in await self?.askTrust($0, of: $1) }
        model.workspace.git.askTrust = { [weak self] repo in await self?.askGitTrust(of: repo.root) }
        showTitle()
    }

    private func handleShortcut(_ command: AppCommand) -> Bool {
        if command.isForApp { return command.sendToApp() }
        if command != .palette { model.showingPalette = false }
        if command == .runCurrent, model.commitFieldFocused {
            model.onCommitShortcut?()
            return true
        }
        if command == .closeTab, model.workspace.allTabs.isEmpty {
            window?.performClose(nil)
            return true
        }
        guard let action = model.action(for: command) else { return false }
        Task { await action() }
        return true
    }

    func toggleFloatingHotkeys() {
        guard let window else { return }
        floatingHotkeys.toggle(relativeTo: window) { [weak self, model] in
            FloatingGuide(model: model) { [weak self] in self?.floatingHotkeys.close() }
        }
    }

    required init?(coder: NSCoder) { fatalError() }

    /// Whether the title bar is on a screen that is still connected.
    private static func isReachable(_ frame: NSRect) -> Bool {
        let bar = NSRect(x: frame.minX, y: frame.maxY - 28, width: frame.width, height: 28)
        return NSScreen.screens.contains { $0.visibleFrame.intersection(bar).width >= 100 }
    }

    // Keep the same logical minimum for split panes when zooming or restoring a window.
    private func fitWorkspace() {
        guard let window else { return }
        let scale = withObservationTracking {
            max(1, model.settings.zoom)
        } onChange: { [weak self] in
            Task { @MainActor in self?.fitWorkspace() }
        }
        let minimum = NSSize(width: 620 * scale, height: 380 * scale)
        window.minSize = minimum
        var frame = window.frame
        guard frame.width < minimum.width || frame.height < minimum.height else { return }
        frame.size.width = max(frame.width, minimum.width)
        frame.size.height = max(frame.height, minimum.height)
        if let screen = window.screen?.visibleFrame {
            frame.origin.x = min(frame.minX, screen.maxX - frame.width)
            frame.origin.y = min(frame.minY, screen.maxY - frame.height)
        }
        window.setFrame(frame, display: true)
    }

    /// Follows the workspace.
    private func showTitle() {
        withObservationTracking {
            let workspace = model.workspace, file = workspace.selected, snapshot = workspace.selectedSnapshot
            window?.title = snapshot?.title ?? file?.name ?? workspace.title
            window?.subtitle = (snapshot == nil && file == nil) ? "" : workspace.title
            window?.representedURL = snapshot == nil ? file.map { URL(fileURLWithPath: $0.path) } : nil
            window?.isDocumentEdited = workspace.tabs.contains(where: \.hasUnsavedText)
        } onChange: { [weak self] in
            Task { @MainActor in self?.showTitle() }
        }
    }

    // MARK: - Closing

    private func ask(_ file: OpenFile) async -> CloseAnswer {
        guard let window else { return .cancel }
        // A question waits until a sheet is gone, and quitting would wait with it.
        model.sheet = nil
        window.makeKeyAndOrderFront(nil)
        model.workspace.select(file)
        let alert = NSAlert()
        alert.messageText = "Do you want to save \(file.name)?"
        alert.informativeText =
            switch file.status {
            case .conflict: "Another program changed the file. Saving replaces that version with yours."
            case .missing: "The file was deleted or moved. Saving creates it again."
            case .normal where file.mayMissEdits:
                "The editor doesn't answer, so your last edits may be missing. Cancel to wait for it."
            case .normal: file.failure ?? "Your edits are lost if you discard them."
            }
        alert.addButton(withTitle: "Save")
        alert.addButton(withTitle: "Cancel")
        let discard = alert.addButton(withTitle: "Discard")
        discard.hasDestructiveAction = true
        discard.keyEquivalent = "d"
        discard.keyEquivalentModifierMask = .command
        return switch await alert.beginSheetModal(for: window) {
        case .alertFirstButtonReturn: .save
        case .alertThirdButtonReturn: .discard
        default: .cancel
        }
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        guard !isClosing else { return false }
        isClosing = true
        Task {
            if await model.workspace.canClose(ask: model.ask) { app.close(model.workspace) }
            isClosing = false
        }
        return false
    }

    func windowDidBecomeMain(_ notification: Notification) {
        app.front = model.workspace
        model.workspace.checkDisk()
        Task { await model.workspace.git.refreshAll() }
    }

    func windowDidResignKey(_ notification: Notification) { Task { await app.saveFiles() } }
    func windowDidMove(_ notification: Notification) {
        keepFrame()
        keystrokes.reposition()
    }
    func windowDidResize(_ notification: Notification) {
        keepFrame()
        keystrokes.reposition()
    }
    func windowWillMiniaturize(_ notification: Notification) { keystrokes.clear() }
    func windowWillClose(_ notification: Notification) {
        model.cancelPendingLaunch()
        (window as? ShortcutWindow)?.clearOverlays()
        floatingHotkeys.close()
        keystrokes.stop()
    }

    private func keepFrame() {
        guard let window, !window.styleMask.contains(.fullScreen) else { return }
        model.workspace.frame = NSStringFromRect(window.frame)
    }

    // MARK: - Trust

    /// Asks about a program that a folder or workspace file names. Nil if the window closes first.
    private func askTrust(_ launch: Launch, of root: String) async -> Bool? {
        guard let window else { return nil }
        let alert = NSAlert()
        alert.alertStyle = .critical
        alert.messageText = "Do you trust the language server of \(Paths.name(root))?"
        alert.informativeText =
            "The folder or its workspace file names this program. It runs with your rights, so allow it only if you "
            + "know where the folder came from.\n\n\(launch.command)"
            + (launch.options.map { "\n\nOptions: \($0)" } ?? "") + "\n\nFolder: \(root)"
        // Return must not run a program by accident.
        alert.addButton(withTitle: "Don't Allow")
        alert.addButton(withTitle: "Allow")
        return switch await alert.beginSheetModal(for: window) {
        case .alertFirstButtonReturn: false
        case .alertSecondButtonReturn: true
        default: nil
        }
    }

    private func askGitTrust(of root: String) async -> Bool? {
        guard let window else { return nil }
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "Trust Git repository in \(Paths.name(root))?"
        alert.informativeText =
            "TinCode will run git in this repository to show status, diffs, branches, and history, "
            + "and will run configured Git hooks when you commit.\n\nFolder: \(root)"
        // Return must not trust a repository by accident.
        alert.addButton(withTitle: "Don't Allow")
        alert.addButton(withTitle: "Allow")
        return switch await alert.beginSheetModal(for: window) {
        case .alertFirstButtonReturn: false
        case .alertSecondButtonReturn: true
        default: nil
        }
    }

    // MARK: - Menus

    @objc func performCommand(_ item: NSMenuItem) {
        guard let command = item.command else { return }
        if command != .palette { model.showingPalette = false }
        // Without a tab, this closes the window, as in other apps.
        if command == .closeTab, model.workspace.tabs.isEmpty { window?.performClose(nil) } else {
            model.perform(command)
        }
    }

    func validateMenuItem(_ item: NSMenuItem) -> Bool {
        guard let command = item.command else { return true }
        item.state = command == .showIgnored && model.workspace.showsIgnored ? .on : .off
        item.toolTip = model.obstacle(to: command)
        return model.action(for: command) != nil || command == .closeTab
    }

    @objc func addFolder(_ sender: Any?) {
        guard let window else { return }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.prompt = "Add"
        panel.beginSheetModal(for: window) { [model] answer in
            guard answer == .OK, let path = panel.url?.path else { return }
            model.attempt { try model.workspace.addRoot(path) }
        }
    }

    @objc func saveWorkspaceAs(_ sender: Any?) {
        guard let window else { return }
        let panel = NSSavePanel()
        panel.nameFieldStringValue = "\(model.workspace.title).tincode-workspace"
        panel.beginSheetModal(for: window) { [model] answer in
            guard answer == .OK, let path = panel.url?.path else { return }
            model.attempt { try model.workspace.saveWorkspace(as: path) }
        }
    }
}

extension NSMenuItem {
    var command: AppCommand? { (representedObject as? String).flatMap(AppCommand.init) }
}

private struct FloatingGuide: View {
    let model: WindowModel
    let dismiss: () -> Void

    var body: some View {
        TinCodeShortcuts.makeView(showingVim: model.settings.vim, showsModeToggle: false, onDismiss: dismiss)
            .zoomed(by: model.settings.zoom)
    }
}
