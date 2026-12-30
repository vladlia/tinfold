import AppKit
import TinCodeCore

@MainActor enum MainMenu {
    static func make(recent: NSMenuDelegate) -> NSMenu {
        let recentMenu = NSMenu(title: "Open Recent")
        recentMenu.delegate = recent
        let recentItem = NSMenuItem(title: "Open Recent", action: nil, keyEquivalent: "")
        recentItem.submenu = recentMenu
        let theme = menu("Appearance", Settings.Theme.allCases.map { theme in
            let item = item(theme.rawValue.capitalized, #selector(AppDelegate.chooseTheme))
            item.representedObject = theme.rawValue
            return item
        })
        let services = NSMenu(title: "Services")
        NSApp.servicesMenu = services
        let window = menu("Window", [
            item("Minimize", #selector(NSWindow.performMiniaturize), "m"), item("Zoom", #selector(NSWindow.performZoom)),
            .separator(), item("Bring All to Front", #selector(NSApplication.arrangeInFront)),
        ])
        NSApp.windowsMenu = window.submenu

        let main = NSMenu()
        main.items = [
            menu("TinCode", [
                item("About TinCode", #selector(NSApplication.orderFrontStandardAboutPanel(_:))), .separator(),
                command(.settings), .separator(),
                submenu(services), .separator(), item("Hide TinCode", #selector(NSApplication.hide), "h"),
                item("Hide Others", #selector(NSApplication.hideOtherApplications), "h", [.command, .option]),
                item("Show All", #selector(NSApplication.unhideAllApplications)), .separator(),
                item("Quit TinCode", #selector(NSApplication.terminate), "q"),
            ]),
            menu("File", [
                command(.newFile), command(.newFolder), command(.newWindow), .separator(),
                command(.openFolder), item("Add Folder to Workspace…", #selector(WorkspaceWindow.addFolder)), recentItem,
                item("Save Workspace As…", #selector(WorkspaceWindow.saveWorkspaceAs)), .separator(),
                command(.save), item("Auto-Save", #selector(AppDelegate.toggleAutoSave)),
                item("Format on Save", #selector(AppDelegate.toggleFormatOnSave)), .separator(),
                command(.closeTab), command(.reopenTab), command(.keepTab),
                item("Close Window", #selector(NSWindow.performClose), "w", [.command, .shift]), .separator(),
                command(.rename), command(.trash), command(.reveal),
            ]),
            menu("Edit", [
                item("Undo", Selector(("undo:")), "z"), item("Redo", Selector(("redo:")), "z", [.command, .shift]),
                .separator(), item("Cut", #selector(NSText.cut), "x"), item("Copy", #selector(NSText.copy(_:)), "c"),
                item("Paste", #selector(NSText.paste), "v"), item("Select All", #selector(NSText.selectAll), "a"),
                .separator(), command(.find), command(.findInFiles), command(.comment), command(.vim),
            ]),
            menu("Code", [
                command(.run), command(.runCurrent), command(.runConfig), .separator(),
                command(.nextError), command(.previousError), command(.errorTip), .separator(),
                command(.nextGitChange), command(.previousGitChange), command(.toggleInlineDiff), .separator(),
                command(.typeInfo), command(.functions), command(.typeFunctions), command(.complete), command(.signature), .separator(),
                command(.quickFix), command(.renameSymbol), command(.format),
            ]),
            menu("Go", [
                command(.palette), command(.quickOpen), .separator(),
                command(.back), command(.forward), .separator(), command(.definition), command(.typeDefinition), command(.peek),
                command(.references), .separator(), command(.symbols), command(.workspaceSymbols), .separator(),
                command(.switchBranch),
            ]),
            menu("View", [
                command(.zoomIn), command(.zoomOut), command(.resetZoom), .separator(),
                command(.files), command(.editor), command(.problems), command(.output), command(.git), .separator(),
                command(.nextTab), command(.previousTab), .separator(), command(.showIgnored),
                command(.keystrokes), command(.shortcutGuide),
                item("Show Hot Keys", #selector(AppDelegate.toggleHotKeys)), theme,
            ]),
            window,
        ]
        return main
    }

    private static func command(_ command: AppCommand) -> NSMenuItem {
        let (key, modifiers) = command.isForTree ? ("", []) : command.menuKey
        let action =
            command.isForApp ? #selector(AppDelegate.performAppCommand) : #selector(WorkspaceWindow.performCommand)
        let item = item(command.label, action, key, modifiers)
        item.representedObject = command.rawValue
        return item
    }

    private static func item(
        _ title: String, _ action: Selector, _ key: String = "", _ modifiers: NSEvent.ModifierFlags = .command
    ) -> NSMenuItem {
        let item = NSMenuItem(title: title, action: action, keyEquivalent: key)
        item.keyEquivalentModifierMask = modifiers
        return item
    }

    private static func menu(_ title: String, _ items: [NSMenuItem]) -> NSMenuItem {
        let menu = NSMenu(title: title)
        menu.items = items
        return submenu(menu)
    }

    private static func submenu(_ menu: NSMenu) -> NSMenuItem {
        let item = NSMenuItem(title: menu.title, action: nil, keyEquivalent: "")
        item.submenu = menu
        return item
    }
}
