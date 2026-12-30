import AppKit
import TinCodeCore
import TinCodeKit

/// Every command with a shortcut. The menus and the keycaps read this table.
enum AppCommand: String, CaseIterable, Shortcut {
    case openFolder = "⌘O"
    case newFile = "⌘N"
    case newFolder = "⇧⌘N"
    case newWindow = "⌥⌘N"
    case save = "⌘S"
    case closeTab = "⌘W"
    case reopenTab = "⇧⌘T"
    case keepTab = "⌥⌘K"
    case reveal = "⌥⌘R"
    // These two work only in the file tree, because they edit text elsewhere.
    case rename = "↩"
    case trash = "⌘⌫"

    case find = "⌘F"
    case findInFiles = "⇧⌘F"
    case comment = "⌘/"
    case vim = "⌥⌘V"

    case nextError = "⌃⌘↓"
    case previousError = "⌃⌘↑"
    case nextGitChange = "⌥⌘↓"
    case previousGitChange = "⌥⌘↑"
    case toggleInlineDiff = "⇧⌘D"
    case errorTip = "⇧⌘E"
    case functions = "⌃⌘I"
    case typeFunctions = "⇧⌃⌘I"
    case typeInfo = "⌘I"
    case complete = "⌘."
    case signature = "⇧⌘I"
    case format = "⌥⌘L"
    case renameSymbol = "⌃⌘R"
    case quickFix = "⌥⌘."
    case run = "⌘R"
    case runCurrent = "⌘↩"
    case runConfig = "⇧⌘R"

    case palette = "⇧⌘P"
    case quickOpen = "⌘P"
    case back = "⌘["
    case forward = "⌘]"
    case definition = "⌃⌘J"
    case typeDefinition = "⌥⌘J"
    case peek = "⌥⌘I"
    case references = "⌃⌘U"
    case symbols = "⇧⌘O"
    case workspaceSymbols = "⌘T"
    case switchBranch = "⌃⌘B"

    case zoomIn = "⌘="
    case zoomOut = "⌘-"
    case resetZoom = "⌘0"
    case files = "⌘1"
    case editor = "⌘2"
    case problems = "⌘3"
    case output = "⌘4"
    case git = "⌘5"
    case showIgnored = "⇧⌘."
    case keystrokes = "⌃⌥⌘K"
    case shortcutGuide = "⇧⌘/"
    case settings = "⌘,"
    case nextTab = "⇧⌘]"
    case previousTab = "⇧⌘["

    var label: String {
        switch self {
        case .openFolder: "Open Folder"
        case .newFile: "New File"
        case .newFolder: "New Folder"
        case .newWindow: "New Window"
        case .save: "Save"
        case .closeTab: "Close Tab"
        case .reopenTab: "Reopen Closed Tab"
        case .keepTab: "Keep Tab"
        case .reveal: "Reveal in Finder"
        case .rename: "Rename"
        case .trash: "Move to Trash"
        case .find: "Find"
        case .findInFiles: "Find in Files"
        case .comment: "Toggle Comment"
        case .vim: "Vim Mode"
        case .nextError: "Next Error"
        case .previousError: "Previous Error"
        case .nextGitChange: "Next Change"
        case .previousGitChange: "Previous Change"
        case .toggleInlineDiff: "Toggle Inline Diff"
        case .errorTip: "Error Tip"
        case .functions: "Functions for Expression"
        case .typeFunctions: "Functions for Type"
        case .typeInfo: "Type Info"
        case .complete: "Autocomplete"
        case .signature: "Signature Help"
        case .format: "Format"
        case .renameSymbol: "Rename Symbol"
        case .quickFix: "Quick Fix"
        case .run: "Run"
        case .runCurrent: "Run Current"
        case .runConfig: "Configure Run"
        case .palette: "Command Palette"
        case .quickOpen: "Quick Open"
        case .back: "Back"
        case .forward: "Forward"
        case .definition: "Go to Definition"
        case .typeDefinition: "Go to Type Definition"
        case .peek: "Peek Source"
        case .references: "References"
        case .symbols: "Symbols in File"
        case .workspaceSymbols: "Symbols in Workspace"
        case .switchBranch: "Switch Branch"
        case .zoomIn: "Zoom In"
        case .zoomOut: "Zoom Out"
        case .resetZoom: "Actual Size"
        case .files: "Files"
        case .editor: "Editor"
        case .problems: "Problems"
        case .output: "Output"
        case .git: "Git"
        case .showIgnored: "Show Ignored Files"
        case .keystrokes: "Show Keystrokes"
        case .shortcutGuide: "Keyboard Shortcuts"
        case .settings: "Settings"
        case .nextTab: "Next Tab"
        case .previousTab: "Previous Tab"
        }
    }

    /// The app runs these, with or without a window.
    var isForApp: Bool { [.openFolder, .newWindow, .vim, .keystrokes, .zoomIn, .zoomOut, .resetZoom].contains(self) }
    var isForTree: Bool { self == .rename || self == .trash }

    /// Menu section for the Shortcut Guide.
    var sectionTitle: String {
        switch self {
        case .openFolder, .newFile, .newFolder, .newWindow, .save, .closeTab, .reopenTab, .keepTab, .reveal, .rename,
            .trash: "File"
        case .find, .findInFiles, .comment, .vim: "Edit"
        case .nextError, .previousError, .nextGitChange, .previousGitChange, .toggleInlineDiff, .errorTip, .functions,
            .typeFunctions, .typeInfo, .complete, .signature, .format, .renameSymbol, .quickFix, .run, .runCurrent,
            .runConfig: "Code"
        case .palette, .quickOpen, .back, .forward, .definition, .typeDefinition, .peek, .references, .symbols,
            .workspaceSymbols, .switchBranch: "Go"
        case .files, .editor, .problems, .output, .git, .showIgnored, .keystrokes, .shortcutGuide, .settings, .nextTab,
            .zoomIn, .zoomOut, .resetZoom, .previousTab:
            "View"
        }
    }

    /// What the language server must be able to do.
    var feature: LanguageFeature? {
        switch self {
        case .functions: .functions
        case .typeFunctions: .typeFunctions
        case .typeInfo: .hover
        case .complete: .completion
        case .signature: .signature
        case .format: .formatting
        case .renameSymbol: .rename
        case .quickFix: .actions
        case .definition: .definition
        case .typeDefinition: .typeDefinition
        case .peek: .peek
        case .references: .references
        case .symbols: .symbols
        case .workspaceSymbols: .workspaceSymbols
        default: nil
        }
    }

    /// The key and modifiers for a menu item.
    var menuKey: (String, NSEvent.ModifierFlags) {
        let symbols: [Character: NSEvent.ModifierFlags] = ["⌃": .control, "⌥": .option, "⇧": .shift, "⌘": .command]
        let modifiers = rawValue.compactMap { symbols[$0] }.reduce(into: NSEvent.ModifierFlags()) { $0.insert($1) }
        let key = rawValue.filter { symbols[$0] == nil }
        return (Self.namedKeys.first { $0.symbol == key }?.character ?? key.lowercased(), modifiers)
    }
}

extension AppCommand {
    @MainActor func sendToApp() -> Bool {
        let item = NSMenuItem()
        item.representedObject = rawValue
        return NSApp.sendAction(#selector(AppDelegate.performAppCommand), to: nil, from: item)
    }

    var paletteIcon: String {
        switch self {
        case .findInFiles: "doc.text.magnifyingglass"
        case .symbols, .workspaceSymbols: "list.bullet"
        case .reveal, .openFolder, .files: "folder"
        case .find, .quickOpen: "magnifyingglass"
        case .run, .runCurrent: "play"
        case .settings, .runConfig: "gearshape"
        case .newFile: "doc.badge.plus"
        case .newFolder: "folder.badge.plus"
        case .newWindow: "macwindow.badge.plus"
        case .trash: "trash"
        case .save: "square.and.arrow.down"
        case .git, .switchBranch: "arrow.triangle.branch"
        case .nextGitChange: "chevron.down"
        case .previousGitChange: "chevron.up"
        case .toggleInlineDiff: "doc.text.magnifyingglass"
        default: "command"
        }
    }
}

extension WindowModel {
    func dismissPalette() {
        showingPalette = false
        if editorIsActive { editor.focus() }
    }

    func runFromPalette(_ command: AppCommand) {
        switch command {
        case .quickOpen, .findInFiles, .symbols, .workspaceSymbols, .quickFix:
            showingPalette = false
        default: dismissPalette()
        }
        if command.isForApp { _ = command.sendToApp() } else { perform(command) }
    }
}
