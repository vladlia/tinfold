import AppKit
import Testing
import WebKit

@testable import TinCodeApp
@testable import TinCodeCore

@MainActor @Test func zoomPersistsWithinBounds() throws {
    let suite = "ZoomTests.\(UUID())"
    let store = try #require(UserDefaults(suiteName: suite))
    defer { store.removePersistentDomain(forName: suite) }
    let settings = Settings(store: store)
    #expect(settings.zoom == 1)
    settings.setZoomStep(99)
    #expect(Settings(store: store).zoom == 1.5)
    settings.setZoomStep(-99)
    #expect(settings.zoom == 0.7)
}

extension Windows {
    @Test func zoomKeepsNarrowWindowsUsable() async throws {
        try await withTrial([:]) { trial in
            let window = try #require(trial.window.window)
            window.setFrame(NSRect(x: 100, y: 100, width: 620, height: 380), display: true)
            trial.app.settings.setZoomStep(5)
            try await wait("fit both panes") { window.frame.width >= 930 && window.frame.height >= 570 }
            trial.app.settings.setZoomStep(0)
            try await wait("restore minimum size") { window.minSize.width == 620 }
        }
    }

    @Test func zoomUpdatesOpenGuide() async throws {
        try await withTrial([:]) { trial in
            let previous = Set(NSApp.windows)
            trial.window.toggleFloatingHotkeys()
            defer { trial.window.floatingHotkeys.close() }
            let guide = try #require(NSApp.windows.first { $0 is NSPanel && !previous.contains($0) })
            let width = guide.frame.width
            trial.app.settings.setZoomStep(-2)
            try await wait("resize open shortcut guide") { guide.frame.width < width }
        }
    }

    @Test func zoomResizesEditorAndChromeTogether() async throws {
        try await withTrial(["a.txt": "one"]) { trial in
            let previous = NSApp.delegate
            NSApp.delegate = trial.delegate
            defer { NSApp.delegate = previous }
            let file = try await trial.open("a.txt")
            let window = try #require(trial.window.window)
            let web = try trial.web
            let frame = window.frame
            let initial = web.convert(web.bounds, to: nil)
            @MainActor func press(_ key: String, _ code: UInt16, shift: Bool = false) throws {
                let event = try #require(NSEvent.keyEvent(
                    with: .keyDown, location: .zero, modifierFlags: shift ? [.command, .shift] : .command,
                    timestamp: 0, windowNumber: window.windowNumber, context: nil, characters: key,
                    charactersIgnoringModifiers: key, isARepeat: false, keyCode: code))
                #expect(window.performKeyEquivalent(with: event))
            }
            try press("+", 24, shift: true)
            try await wait("zoom the editor and sidebar") {
                let rect = web.convert(web.bounds, to: nil)
                return rect.minX > initial.minX && rect.width / web.bounds.width > 1.09
            }
            #expect(trial.app.settings.zoom == 1.1)
            try press("-", 27)
            #expect(trial.app.settings.zoom == 1)
            try press("=", 24)
            #expect(trial.app.settings.zoom == 1.1)
            try press("+", 69)
            #expect(trial.app.settings.zoom == 1.2)
            try press("0", 29)
            #expect(trial.app.settings.zoom == 1)
            #expect(window.frame == frame)
            try await trial.shows(file)
        }
    }
}
