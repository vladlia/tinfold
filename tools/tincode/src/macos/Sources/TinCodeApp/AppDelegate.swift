import AppKit
import TinCodeCore

@main
@MainActor final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate, NSMenuItemValidation {
    let app: Workspaces
    private var windows: [UUID: WorkspaceWindow] = [:]

    /// A signed app has the icon in its own resources, and a SwiftPM run has it in the package's.
    static let appIcon: NSImage? = {
        let url =
            Bundle.main.url(forResource: "TinCode", withExtension: "icns")
            ?? Bundle.module.url(forResource: "TinCode", withExtension: "icns")
        return url.flatMap(NSImage.init(contentsOf:))
    }()

    static func main() {
        // Otherwise macOS asks the app to open each argument as a document too.
        UserDefaults.standard.register(defaults: ["NSTreatUnknownArgumentsAsOpen": "NO"])
        let delegate = AppDelegate()
        NSApplication.shared.delegate = delegate
        // A program without a bundle has no Dock icon or menu bar by itself.
        NSApp.setActivationPolicy(.regular)
        if let icon = appIcon { NSApp.applicationIconImage = icon }
        withExtendedLifetime(delegate) { NSApp.run() }
    }

    override convenience init() {
        // Tests and trials keep their state apart from the reader's.
        let folder =
            ProcessInfo.processInfo.environment["TINCODE_STATE"].map { URL(fileURLWithPath: $0) }
            ?? .applicationSupportDirectory.appendingPathComponent("TinCode")
        self.init(app: Workspaces(folder: folder, settings: Settings()))
    }

    init(app: Workspaces) {
        self.app = app
        super.init()
        app.show = { [weak self] in self?.show($0) }
        app.hide = { [weak self] in self?.windows.removeValue(forKey: $0.id)?.close() }
    }

    private func show(_ workspace: Workspace) {
        let window = windows[workspace.id] ?? WorkspaceWindow(workspace, app: app)
        windows[workspace.id] = window
        window.showWindow(nil)
    }

    func applicationWillFinishLaunching(_ notification: Notification) {
        if let icon = Self.appIcon { NSApp.applicationIconImage = icon }
        NSApp.mainMenu = MainMenu.make(recent: self)
        showTheme()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        app.restoreAll()
        let paths = Array(CommandLine.arguments.dropFirst().drop { $0.hasPrefix("-") })
        Task {
            await open(paths)
            if app.open.isEmpty { app.add() }
            NSApp.activate()
        }
    }

    /// Follows the setting.
    private func showTheme() {
        withObservationTracking {
            NSApp.appearance =
                switch app.settings.theme {
                case .system: nil
                case .light: NSAppearance(named: .aqua)
                case .dark: NSAppearance(named: .darkAqua)
                }
        } onChange: { [weak self] in
            Task { @MainActor in self?.showTheme() }
        }
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        Task { await open(urls.map(\.path)) }
    }

    private func open(_ paths: [String]) async {
        do { try await app.open(paths) } catch { NSAlert(error: error).runModal() }
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows: Bool) -> Bool {
        if app.open.isEmpty { app.add() }
        return true
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        for workspace in app.open { workspace.checkDisk() }
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        Task {
            let canQuit = await canQuit()
            if canQuit {
                app.save()
                await app.stopServers()
            }
            NSApp.reply(toApplicationShouldTerminate: canQuit)
        }
        return .terminateLater
    }

    /// Asks in every window with text that can't be saved by itself.
    func canQuit() async -> Bool {
        await app.canQuit { [self] file in
            let owner = app.open.first { $0.tabs.contains(file) }
            return await owner.flatMap(window)?.model.ask(file) ?? .cancel
        }
    }

    func window(of workspace: Workspace) -> WorkspaceWindow? { windows[workspace.id] }

    // MARK: - Menus

    @objc func performAppCommand(_ item: NSMenuItem) {
        switch item.command {
        case .openFolder: chooseFolder(nil)
        case .newWindow: app.add()
        case .zoomIn: app.settings.setZoomStep(app.settings.zoomStep + 1)
        case .zoomOut: app.settings.setZoomStep(app.settings.zoomStep - 1)
        case .resetZoom: app.settings.setZoomStep(0)
        case .vim: app.settings.vim.toggle()
        case .keystrokes:
            app.settings.showKeystrokes.toggle()
            if !app.settings.showKeystrokes {
                for window in windows.values { window.keystrokes.clear() }
            }
        default: break
        }
    }

    func validateMenuItem(_ item: NSMenuItem) -> Bool {
        if let command = item.command {
            if command == .vim { item.state = app.settings.vim ? .on : .off }
            else if command == .keystrokes { item.state = app.settings.showKeystrokes ? .on : .off }
            else { item.state = .off }
            return true
        }
        if item.action == #selector(toggleAutoSave) { item.state = app.settings.autoSaves ? .on : .off }
        if item.action == #selector(toggleFormatOnSave) { item.state = app.settings.formatsOnSave ? .on : .off }
        if item.action == #selector(toggleHotKeys) { item.state = app.settings.showHotKeys ? .on : .off }
        if item.action == #selector(chooseTheme) {
            item.state = item.representedObject as? String == app.settings.theme.rawValue ? .on : .off
        }
        return true
    }

    @objc func chooseFolder(_ sender: Any?) {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = true
        panel.allowsMultipleSelection = true
        guard panel.runModal() == .OK else { return }
        Task { await open(panel.urls.map(\.path)) }
    }

    @objc func toggleAutoSave(_ sender: Any?) { app.settings.autoSaves.toggle() }

    @objc func toggleFormatOnSave(_ sender: Any?) { app.settings.formatsOnSave.toggle() }

    @objc func toggleHotKeys(_ sender: Any?) { app.settings.showHotKeys.toggle() }

    @objc func chooseTheme(_ item: NSMenuItem) {
        (item.representedObject as? String).flatMap(Settings.Theme.init).map { app.settings.theme = $0 }
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.items = app.recent.enumerated().map { index, state in
            let item = NSMenuItem(title: state.title, action: #selector(openRecent), keyEquivalent: "")
            item.tag = index
            item.toolTip = state.file ?? state.roots.joined(separator: "\n")
            return item
        }
        if !menu.items.isEmpty { menu.addItem(.separator()) }
        menu.addItem(NSMenuItem(title: "Clear Menu", action: #selector(clearRecent), keyEquivalent: ""))
    }

    @objc func openRecent(_ item: NSMenuItem) {
        if app.recent.indices.contains(item.tag) { app.restore(app.recent[item.tag]) }
    }

    @objc func clearRecent(_ sender: Any?) { app.forgetRecent() }
}
