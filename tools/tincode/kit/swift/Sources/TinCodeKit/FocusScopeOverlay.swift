import AppKit

/// Tracks a double-tap-and-hold of the Shift key without false triggers from normal typing or shortcuts.
public struct DoubleShiftTracker: Sendable {
    public var doubleTapWindow: TimeInterval
    public var maxTapDuration: TimeInterval

    public private(set) var isActive = false
    private var wasShiftDown = false
    private var pendingTapDownTime: TimeInterval?
    private var lastTapUpTime: TimeInterval?

    public init(doubleTapWindow: TimeInterval = 0.35, maxTapDuration: TimeInterval = 0.30) {
        self.doubleTapWindow = doubleTapWindow
        self.maxTapDuration = maxTapDuration
    }

    @discardableResult
    public mutating func flagsChanged(
        shiftPressed: Bool, otherModifiers: Bool, timestamp: TimeInterval
    ) -> Bool {
        if otherModifiers {
            let changed = isActive
            isActive = false
            pendingTapDownTime = nil
            lastTapUpTime = nil
            // Preserve physical Shift state so releasing another modifier before Shift
            // cannot register as a fresh Shift press.
            wasShiftDown = shiftPressed
            return changed
        }
        let previouslyActive = isActive
        if shiftPressed && !wasShiftDown {
            if let lastUp = lastTapUpTime, timestamp - lastUp <= doubleTapWindow {
                isActive = true
                lastTapUpTime = nil
                pendingTapDownTime = nil
            } else {
                pendingTapDownTime = timestamp
            }
        } else if !shiftPressed && wasShiftDown {
            if isActive {
                isActive = false
                lastTapUpTime = nil
            } else if let down = pendingTapDownTime, timestamp - down <= maxTapDuration {
                lastTapUpTime = timestamp
            }
            pendingTapDownTime = nil
        }
        wasShiftDown = shiftPressed
        return isActive != previouslyActive
    }

    /// Any non-modifier key press disqualifies the current Shift hold from counting as a tap.
    public mutating func keyDown() {
        pendingTapDownTime = nil
        lastTapUpTime = nil
    }

    public mutating func reset() {
        isActive = false
        wasShiftDown = false
        pendingTapDownTime = nil
        lastTapUpTime = nil
    }
}

/// Detects a quick double-tap of Control (⌃+⌃) without false triggers from Control chords.
public struct DoubleControlTapTracker: Sendable {
    public var doubleTapWindow: TimeInterval
    public var maxTapDuration: TimeInterval

    private var wasControlDown = false
    private var pendingTapDownTime: TimeInterval?
    private var lastTapUpTime: TimeInterval?

    public init(doubleTapWindow: TimeInterval = 0.35, maxTapDuration: TimeInterval = 0.28) {
        self.doubleTapWindow = doubleTapWindow
        self.maxTapDuration = maxTapDuration
    }

    /// Returns `true` when the second clean Control tap completes.
    public mutating func flagsChanged(
        controlPressed: Bool, otherModifiers: Bool, timestamp: TimeInterval
    ) -> Bool {
        if otherModifiers {
            pendingTapDownTime = nil
            lastTapUpTime = nil
            wasControlDown = controlPressed
            return false
        }
        var fired = false
        if controlPressed && !wasControlDown {
            pendingTapDownTime = timestamp
        } else if !controlPressed && wasControlDown {
            if let down = pendingTapDownTime, timestamp - down <= maxTapDuration {
                if let lastUp = lastTapUpTime, timestamp - lastUp <= doubleTapWindow {
                    fired = true
                    lastTapUpTime = nil
                } else {
                    lastTapUpTime = timestamp
                }
            } else {
                lastTapUpTime = nil
            }
            pendingTapDownTime = nil
        }
        wasControlDown = controlPressed
        return fired
    }

    public mutating func keyDown() {
        pendingTapDownTime = nil
        lastTapUpTime = nil
    }

    public mutating func reset() {
        wasControlDown = false
        pendingTapDownTime = nil
        lastTapUpTime = nil
    }
}

/// Transparent full-window overlay that draws a minimal circular focus reticle at the pointer.
@MainActor
public final class FocusScopeOverlayView: NSView {
    public static let diameter: CGFloat = 68
    public static let cardinalTickLength: CGFloat = 20
    public static let diagonalTickLength: CGFloat = 5
    private static let dirtyMargin: CGFloat = 10

    private var pointer: NSPoint = .zero
    private var active = false
    private var pointerInside = false
    private var cursorHidden = false

    public var visibilityChanged: (() -> Void)?
    public var isScopeVisible: Bool { !isHidden }
    public var isCursorHidden: Bool { cursorHidden }

    public override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        isHidden = true
        wantsLayer = true
        layer?.zPosition = 1000
    }

    required init?(coder: NSCoder) { fatalError() }

    public override func hitTest(_ point: NSPoint) -> NSView? { nil }

    public override func viewWillMove(toWindow newWindow: NSWindow?) {
        if newWindow == nil {
            setActive(false, at: .zero)
        }
        super.viewWillMove(toWindow: newWindow)
    }

    public func setActive(_ active: Bool, at windowPoint: NSPoint) {
        self.active = active
        if active {
            let local = convert(windowPoint, from: nil)
            pointer = local
            pointerInside = bounds.contains(local)
            syncVisibility(invalidating: pointerInside ? reticleRect(around: local) : nil)
        } else {
            let oldRect = isHidden ? nil : reticleRect(around: pointer)
            pointerInside = false
            syncVisibility(invalidating: oldRect)
        }
    }

    public func updatePointer(windowPoint: NSPoint) {
        guard active else { return }
        let oldRect = isHidden ? nil : reticleRect(around: pointer)
        let next = convert(windowPoint, from: nil)
        let inside = bounds.contains(next)
        guard next != pointer || inside != pointerInside else { return }
        pointer = next
        pointerInside = inside
        let newRect = inside ? reticleRect(around: next) : nil
        syncVisibility(invalidating: unionRect(oldRect, newRect))
    }

    public func pointerExited() {
        guard active, pointerInside else { return }
        let oldRect = reticleRect(around: pointer)
        pointerInside = false
        syncVisibility(invalidating: oldRect)
    }

    /// Processes window events to drive `tracker` and this overlay together.
    public func handle(_ event: NSEvent, tracker: inout DoubleShiftTracker, in window: NSWindow) {
        switch event.type {
        case .flagsChanged:
            let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
            let shiftPressed = flags.contains(.shift)
            let otherModifiers = !flags.subtracting([.shift, .capsLock, .numericPad, .function]).isEmpty
            if tracker.flagsChanged(
                shiftPressed: shiftPressed, otherModifiers: otherModifiers, timestamp: event.timestamp)
            {
                setActive(tracker.isActive, at: window.mouseLocationOutsideOfEventStream)
            }
        case .keyDown:
            tracker.keyDown()
        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged, .mouseEntered:
            if tracker.isActive {
                updatePointer(windowPoint: event.locationInWindow)
            }
        case .mouseExited:
            if tracker.isActive {
                pointerExited()
            }
        default:
            break
        }
    }

    private func syncVisibility(invalidating rect: NSRect?) {
        let shouldShow = active && pointerInside
        if shouldShow != isScopeVisible {
            isHidden = !shouldShow
            visibilityChanged?()
        }
        setCursorHidden(shouldShow)
        if let rect {
            setNeedsDisplay(rect)
        }
    }

    private func setCursorHidden(_ hidden: Bool) {
        guard hidden != cursorHidden else { return }
        cursorHidden = hidden
        if hidden {
            NSCursor.hide()
        } else {
            NSCursor.unhide()
        }
    }

    private func reticleRect(around center: NSPoint) -> NSRect {
        let half = (Self.diameter / 2) + Self.dirtyMargin
        return NSRect(x: center.x - half, y: center.y - half, width: half * 2, height: half * 2)
    }

    private func unionRect(_ a: NSRect?, _ b: NSRect?) -> NSRect? {
        switch (a, b) {
        case (let r1?, let r2?): r1.union(r2)
        case (let r?, nil), (nil, let r?): r
        case (nil, nil): nil
        }
    }

    private var reticleBaseColor: NSColor {
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        return isDark ? .white : NSColor(calibratedRed: 0.11, green: 0.14, blue: 0.21, alpha: 1)
    }

    private func drawTicks(
        in ctx: CGContext, baseColor: NSColor, center: NSPoint, radius: CGFloat,
        startAngle: CGFloat, length: CGFloat, lineWidth: CGFloat, alpha: CGFloat
    ) {
        ctx.setStrokeColor(baseColor.withAlphaComponent(alpha).cgColor)
        ctx.setLineWidth(lineWidth)
        for step in 0..<4 {
            let angle = startAngle + CGFloat(step) * (.pi / 2)
            let dx = cos(angle)
            let dy = sin(angle)
            ctx.move(to: NSPoint(x: center.x + dx * radius, y: center.y + dy * radius))
            ctx.addLine(to: NSPoint(
                x: center.x + dx * (radius - length),
                y: center.y + dy * (radius - length)))
        }
        ctx.strokePath()
    }

    public override func draw(_ dirtyRect: NSRect) {
        guard !isHidden, let ctx = NSGraphicsContext.current?.cgContext else { return }
        let radius = Self.diameter / 2
        let center = pointer
        let baseColor = reticleBaseColor

        ctx.saveGState()
        ctx.setShouldAntialias(true)
        ctx.setLineCap(.butt)
        ctx.setShadow(
            offset: .zero, blur: 4,
            color: baseColor.withAlphaComponent(0.45).cgColor)

        ctx.setStrokeColor(baseColor.withAlphaComponent(0.92).cgColor)
        ctx.setLineWidth(1.6)
        ctx.addEllipse(in: NSRect(
            x: center.x - radius, y: center.y - radius,
            width: Self.diameter, height: Self.diameter))
        ctx.strokePath()

        drawTicks(
            in: ctx, baseColor: baseColor, center: center, radius: radius,
            startAngle: 0, length: Self.cardinalTickLength, lineWidth: 1.6, alpha: 0.92)
        drawTicks(
            in: ctx, baseColor: baseColor, center: center, radius: radius,
            startAngle: .pi / 4, length: Self.diagonalTickLength, lineWidth: 1.3, alpha: 0.75)

        ctx.restoreGState()
    }
}
