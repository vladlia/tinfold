// Makes TinCode.icns from AppIcon.png (large) and FoxSmall.png (small). Run from this folder with swift build.swift [iconset folder].
import AppKit

/// Large sizes use the pre-rendered macOS squircle AppIcon.png; small sizes (<= 32 pt)
/// use the simplified FoxSmall.png clipped to the matching macOS rounded-square tile.
let drawings = (large: NSImage(contentsOfFile: "AppIcon.png")!, small: NSImage(contentsOfFile: "FoxSmall.png")!)

func icon(points: Int, pixels: Int) -> Data {
    let bitmap = NSBitmapImageRep(
        bitmapDataPlanes: nil, pixelsWide: pixels, pixelsHigh: pixels, bitsPerSample: 8, samplesPerPixel: 4,
        hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    let context = NSGraphicsContext(bitmapImageRep: bitmap)!
    NSGraphicsContext.current = context
    context.imageInterpolation = .high
    if points <= 32 {
        let size = CGFloat(pixels)
        let inset = size * (100.0 / 1024.0)
        let tile = NSRect(x: inset, y: inset, width: size - inset * 2, height: size - inset * 2)
        let radius = tile.width * 0.2237
        NSBezierPath(roundedRect: tile, xRadius: radius, yRadius: radius).addClip()
        drawings.small.draw(in: tile)
    } else {
        drawings.large.draw(in: NSRect(x: 0, y: 0, width: pixels, height: pixels))
    }
    context.flushGraphics()
    return bitmap.representation(using: .png, properties: [:])!
}

func buildIcon() {
    let files = FileManager.default
    let kept = CommandLine.arguments.dropFirst().first
    let folder = kept.map { URL(fileURLWithPath: $0) }
        ?? files.temporaryDirectory.appendingPathComponent("\(UUID().uuidString).iconset")
    do {
        try files.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { if kept == nil { try? files.removeItem(at: folder) } }
        for points in [16, 32, 128, 256, 512] {
            try icon(points: points, pixels: points)
                .write(to: folder.appendingPathComponent("icon_\(points)x\(points).png"))
            try icon(points: points, pixels: points * 2)
                .write(to: folder.appendingPathComponent("icon_\(points)x\(points)@2x.png"))
        }
        let output = "../Sources/TinCodeApp/Resources/TinCode.icns"
        let pack = try Process.run(
            URL(fileURLWithPath: "/usr/bin/iconutil"), arguments: ["-c", "icns", folder.path, "-o", output])
        pack.waitUntilExit()
        if pack.terminationStatus != 0 { fatalError("iconutil failed") }
    } catch {
        fatalError("\(error)")
    }
}

let _: Void = buildIcon()
