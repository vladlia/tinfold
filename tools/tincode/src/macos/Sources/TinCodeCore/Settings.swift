import Foundation

/// The reader's choices, for all windows.
@MainActor @Observable public final class Settings {
    public enum Theme: String, CaseIterable { case system, light, dark }

    public private(set) var zoomStep: Int
    public var zoom: CGFloat { CGFloat(10 + zoomStep) / 10 }

    public func setZoomStep(_ step: Int) {
        zoomStep = Self.clamped(step)
        store.set(zoomStep, forKey: "zoomStep")
    }

    private static func clamped(_ step: Int) -> Int { min(5, max(-3, step)) }

    public var autoSaves: Bool { didSet { store.set(autoSaves, forKey: "autoSaves") } }
    /// Only on ⌘S, so that an auto-save never changes the text under the cursor.
    public var formatsOnSave: Bool { didSet { store.set(formatsOnSave, forKey: "formatsOnSave") } }
    public var showHotKeys: Bool { didSet { store.set(showHotKeys, forKey: "showHotKeys") } }
    public var showKeystrokes: Bool { didSet { store.set(showKeystrokes, forKey: "showKeystrokes") } }
    public var alwaysSelectOpenedFile: Bool { didSet { store.set(alwaysSelectOpenedFile, forKey: "alwaysSelectOpenedFile") } }
    public var openOnTreeSelect: Bool { didSet { store.set(openOnTreeSelect, forKey: "openOnTreeSelect") } }
    public var vim: Bool { didSet { store.set(vim, forKey: "vim") } }
    public var theme: Theme { didSet { store.set(theme.rawValue, forKey: "theme") } }
    /// How long after the last edit an auto-save runs.
    @ObservationIgnored var saveDelay = Duration.seconds(1.5)

    @ObservationIgnored private let store: UserDefaults

    public init(store: UserDefaults = .standard) {
        self.store = store
        zoomStep = Self.clamped(store.integer(forKey: "zoomStep"))
        autoSaves = store.object(forKey: "autoSaves") as? Bool ?? true
        formatsOnSave = store.bool(forKey: "formatsOnSave")
        showHotKeys = store.object(forKey: "showHotKeys") as? Bool ?? true
        showKeystrokes = store.bool(forKey: "showKeystrokes")
        alwaysSelectOpenedFile = store.object(forKey: "alwaysSelectOpenedFile") as? Bool ?? true
        openOnTreeSelect = store.object(forKey: "openOnTreeSelect") as? Bool ?? true
        vim = store.bool(forKey: "vim")
        theme = store.string(forKey: "theme").flatMap(Theme.init) ?? .system
    }
}
