import SwiftUI

/// Native counterparts of the colors in `ink.css`.
public enum Ink {
    public static let canvas = Color(light: "fbfaf7", dark: "0f1219")
    public static let surface = Color(light: "f2f0ea", dark: "151a24")
    public static let elevated = Color(light: "ffffff", dark: "1a202c")
    public static let control = Color(light: "e6e3da", dark: "1c2331")
    public static let border = Color(light: "d5d1c6", dark: "263042")
    public static let stroke = Color(light: "283652", dark: "bacae4").opacity(0.24)
    public static let text = Color(light: "232b3a", dark: "dde4f0")
    public static let secondary = Color(light: "5a6579", dark: "8e9bb3")
    public static let sky = Color(light: "1f6fa8", dark: "6bb1e0")
    public static let amber = Color(light: "8f5f0a", dark: "e6b467")
    public static let mint = Color(light: "1c7a4d", dark: "6cc89b")
    public static let coral = Color(light: "b83a3a", dark: "e07d7d")

    public static func heading(_ size: CGFloat) -> Font {
        .custom("ChalkboardSE-Bold", size: size)
    }
}

/// A grid of dots, 16 points apart.
public struct InkCanvas: View {
    public init() {}

    public var body: some View {
        Canvas { context, size in
            var dots = Path()
            for x in stride(from: 8.0, to: size.width, by: 16) {
                for y in stride(from: 8.0, to: size.height, by: 16) {
                    dots.addEllipse(in: CGRect(x: x - 1, y: y - 1, width: 2, height: 2))
                }
            }
            context.fill(dots, with: .color(Ink.text.opacity(0.055)))
        }.background(Ink.canvas).allowsHitTesting(false)
    }
}

/// A slight bow in the long edges looks drawn by hand.
public struct InkFrame: Shape {
    public init() {}

    public func path(in rect: CGRect) -> Path {
        let w = rect.width
        let h = rect.height
        let r = min(9, min(w, h) / 2)
        var path = Path()
        path.move(to: CGPoint(x: r, y: 1))
        path.addQuadCurve(to: CGPoint(x: w - r, y: 1), control: CGPoint(x: w * 0.65, y: -0.6))
        path.addQuadCurve(to: CGPoint(x: w - 1, y: r), control: CGPoint(x: w, y: 1))
        path.addLine(to: CGPoint(x: w - 1, y: h - r))
        path.addQuadCurve(to: CGPoint(x: w - r, y: h - 1), control: CGPoint(x: w - 1, y: h))
        path.addQuadCurve(to: CGPoint(x: r, y: h - 1), control: CGPoint(x: w * 0.4, y: h - 2.5))
        path.addQuadCurve(to: CGPoint(x: 1, y: h - r), control: CGPoint(x: 0, y: h - 1))
        path.addLine(to: CGPoint(x: 1, y: r))
        path.addQuadCurve(to: CGPoint(x: r, y: 1), control: CGPoint(x: 1, y: 0))
        path.closeSubpath()
        return path
    }
}

extension View {
    public func inkTheme() -> some View {
        foregroundStyle(Ink.text)
            .background(InkCanvas())
            .tint(Ink.sky)
            .preferredColorScheme(.dark)
    }

    public func box(border: Color = Ink.stroke) -> some View {
        padding(13).frame(maxWidth: .infinity, alignment: .leading)
            .background(Ink.surface, in: InkFrame())
            .overlay(InkFrame().stroke(border, lineWidth: 1).allowsHitTesting(false))
    }
}

extension Color {
    fileprivate init(light: String, dark: String) {
        let light = NSColor(Color(hex: light)), dark = NSColor(Color(hex: dark))
        self.init(nsColor: NSColor(name: nil) { $0.bestMatch(from: [.aqua, .darkAqua]) == .aqua ? light : dark })
    }

    /// Creates a color from a `#rrggbb` hex string (falls back to white on malformed input).
    public init(hex: String) {
        let cleaned = hex.trimmingCharacters(in: CharacterSet(charactersIn: "#"))
        var value: UInt64 = 0
        guard cleaned.count == 6, Scanner(string: cleaned).scanHexInt64(&value) else {
            self = .white
            return
        }
        self.init(
            red: Double((value >> 16) & 0xFF) / 255.0,
            green: Double((value >> 8) & 0xFF) / 255.0,
            blue: Double(value & 0xFF) / 255.0
        )
    }
}
