import Foundation
import Testing
import TinCodeKit

@Suite struct SharedOverlayTests {
    @Test func doubleControlTapFiresOnlyOnTwoQuickCleanTaps() {
        var tracker = DoubleControlTapTracker()
        let f1 = tracker.flagsChanged(controlPressed: true, otherModifiers: false, timestamp: 1.00)
        let f2 = tracker.flagsChanged(controlPressed: false, otherModifiers: false, timestamp: 1.10)
        let f3 = tracker.flagsChanged(controlPressed: true, otherModifiers: false, timestamp: 1.22)
        let f4 = tracker.flagsChanged(controlPressed: false, otherModifiers: false, timestamp: 1.30)
        #expect(!f1 && !f2 && !f3 && f4)

        // Control chord with another key never triggers.
        tracker.reset()
        let c1 = tracker.flagsChanged(controlPressed: true, otherModifiers: false, timestamp: 2.00)
        tracker.keyDown()
        let c2 = tracker.flagsChanged(controlPressed: false, otherModifiers: false, timestamp: 2.08)
        let c3 = tracker.flagsChanged(controlPressed: true, otherModifiers: false, timestamp: 2.15)
        let c4 = tracker.flagsChanged(controlPressed: false, otherModifiers: false, timestamp: 2.22)
        #expect(!c1 && !c2 && !c3 && !c4)
    }

    @MainActor
    @Test func focusScopeCardinalTicksExtendTowardCenter() {
        #expect(FocusScopeOverlayView.cardinalTickLength >= 18)
        #expect(FocusScopeOverlayView.cardinalTickLength > FocusScopeOverlayView.diagonalTickLength)
        #expect(FocusScopeOverlayView.cardinalTickLength < FocusScopeOverlayView.diameter / 2)
    }
}
