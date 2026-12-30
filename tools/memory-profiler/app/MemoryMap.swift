import AppKit
import MetalKit

private let metalSource = """
#include <metal_stdlib>
using namespace metal;

struct Rectangle { float4 bounds; float4 style; };
struct Vertex {
    float4 position [[position]];
    float4 bounds [[flat]];
    float4 style [[flat]];
};

vertex Vertex block_vertex(uint vid [[vertex_id]], uint iid [[instance_id]],
                           const device Rectangle *rectangles [[buffer(0)]],
                           constant float2 &screen [[buffer(1)]]) {
    Rectangle rectangle = rectangles[iid];
    float2 corner = float2(vid & 1, vid >> 1);
    float2 pixel = rectangle.bounds.xy + corner * rectangle.bounds.zw;
    float2 position = pixel / screen * float2(2, -2) + float2(-1, 1);
    return {float4(position, 0, 1), rectangle.bounds, rectangle.style};
}

fragment float4 block_fragment(Vertex in [[stage_in]]) {
    float2 point = in.position.xy - in.bounds.xy;
    float2 edge = min(point, in.bounds.zw - point);
    if (in.bounds.z > 3 && min(edge.x, edge.y) < 0.9) return float4(0.05, 0.09, 0.13, 1);
    if (in.style.a == 0) {
        float stripe = fmod(in.position.x + in.position.y, 7.0);
        return stripe < 2.5 ? float4(0.48, 0.43, 0.56, 1) : float4(0.23, 0.21, 0.30, 1);
    }
    return in.style;
}
"""

enum Palette {
    static let background = NSColor(srgbRed: 0.055, green: 0.086, blue: 0.118, alpha: 1)
    static let panel = NSColor(srgbRed: 0.074, green: 0.11, blue: 0.15, alpha: 1)
    static let line = NSColor(srgbRed: 0.28, green: 0.33, blue: 0.39, alpha: 1)
    static let secondary = NSColor(srgbRed: 0.69, green: 0.75, blue: 0.82, alpha: 1)
    static let text = NSColor(srgbRed: 0.94, green: 0.96, blue: 0.98, alpha: 1)
    static let heap = NSColor(srgbRed: 0.16, green: 0.81, blue: 0.9, alpha: 1)
    static let arena = NSColor(srgbRed: 0.47, green: 0.83, blue: 0.65, alpha: 1)
    static let history = NSColor(srgbRed: 0.48, green: 0.43, blue: 0.56, alpha: 1)
}

private struct Rectangle {
    let bounds: SIMD4<Float>
    let style: SIMD4<Float>
}

private final class BlockRenderer: NSObject, MTKViewDelegate {
    private let device: MTLDevice
    private let commands: MTLCommandQueue
    private let pipeline: MTLRenderPipelineState
    private var buffers: [MTLBuffer?] = [nil, nil, nil]
    private var slot = 0
    private let available = DispatchSemaphore(value: 3)
    var rectangles: [Rectangle] = []
    var historyCount = 0

    init(device: MTLDevice) throws {
        self.device = device
        guard let queue = device.makeCommandQueue() else { throw EngineError.closed }
        commands = queue
        let library = try device.makeLibrary(source: metalSource, options: nil)
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = library.makeFunction(name: "block_vertex")
        descriptor.fragmentFunction = library.makeFunction(name: "block_fragment")
        descriptor.colorAttachments[0].pixelFormat = .bgra8Unorm
        pipeline = try device.makeRenderPipelineState(descriptor: descriptor)
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

    func draw(in view: MTKView) {
        guard available.wait(timeout: .now()) == .success else { return }
        guard let pass = view.currentRenderPassDescriptor, let drawable = view.currentDrawable,
              let command = commands.makeCommandBuffer(), let encoder = command.makeRenderCommandEncoder(descriptor: pass)
        else { available.signal(); return }

        if !rectangles.isEmpty {
            let bytes = rectangles.count * MemoryLayout<Rectangle>.stride
            if buffers[slot]?.length ?? 0 < bytes {
                buffers[slot] = device.makeBuffer(length: max(bytes, (buffers[slot]?.length ?? 0) * 2),
                                                  options: .storageModeShared)
            }
            if let buffer = buffers[slot] {
                rectangles.withUnsafeBytes { source in
                    if let base = source.baseAddress { buffer.contents().copyMemory(from: base, byteCount: bytes) }
                }
                var screen = SIMD2<Float>(Float(view.drawableSize.width), Float(view.drawableSize.height))
                encoder.setRenderPipelineState(pipeline)
                encoder.setVertexBuffer(buffer, offset: 0, index: 0)
                encoder.setVertexBytes(&screen, length: MemoryLayout<SIMD2<Float>>.size, index: 1)
                if historyCount > 0 {
                    encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4, instanceCount: historyCount)
                }
                if rectangles.count > historyCount {
                    encoder.setVertexBufferOffset(historyCount * MemoryLayout<Rectangle>.stride, index: 0)
                    encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4,
                                           instanceCount: rectangles.count - historyCount)
                }
            }
        }
        encoder.endEncoding()
        command.present(drawable)
        command.addCompletedHandler { [available] _ in available.signal() }
        command.commit()
        slot = (slot + 1) % buffers.count
    }
}

private final class MapPlot: MTKView {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

private struct HoverContext: Equatable {
    let event: Int?
    let first: Int
    let tree: ArenaTree
    let axis: AddressAxis
    let range: AddressRange
    let plot: CGRect
}

final class MemoryMap: NSView {
    static let rulerHeight: CGFloat = 40
    static let heapHeight: CGFloat = 38
    static let rowHeight: CGFloat = 20
    private var metal: MTKView?
    private var renderer: BlockRenderer?
    private let tooltip = BlockTooltip()
    private var tracking: NSTrackingArea?
    private var hoverTimer: Timer?
    private var hoverID = UUID()
    private var hoverContext: HoverContext?
    var displayedEvent: Int?
    var onInspect: ((BlockQuery, @escaping (BlockDetails?) -> Void) -> Void)?
    var labels: [String] = ["Heap"]
    var tree = ArenaTree()
    var first = 1
    var visibleArenaRows = 1
    var showsArenaScroller = false {
        didSet { if oldValue != showsArenaScroller { needsLayout = true } }
    }
    var axis = AddressAxis()
    var range = AddressRange(low: 0, high: 1)
    var blocks: [MemoryBlock] = []
    var onScroll: ((NSEvent) -> Void)?
    var onMagnify: ((NSEvent) -> Void)?
    var plotMessage = "Open a Tinfold memory trace to begin."

    override var isFlipped: Bool { true }
    private var gutter: CGFloat { min(265, bounds.width * 0.33) }
    private let padding: CGFloat = 12
    private var width: CGFloat { max(1, bounds.width - gutter - 2 * padding - (showsArenaScroller ? 15 : 0)) }
    private var plotFrame: CGRect {
        CGRect(x: gutter + padding, y: Self.rulerHeight, width: width,
               height: max(1, bounds.height - Self.rulerHeight))
    }

    override init(frame: NSRect) {
        super.init(frame: frame)
        if let device = MTLCreateSystemDefaultDevice(), let renderer = try? BlockRenderer(device: device) {
            let view = MapPlot(frame: .zero, device: device)
            view.colorPixelFormat = .bgra8Unorm
            view.clearColor = MTLClearColor(red: 0.055, green: 0.086, blue: 0.118, alpha: 0.0)
            view.layer?.isOpaque = false
            view.isPaused = true
            view.enableSetNeedsDisplay = true
            view.delegate = renderer
            metal = view
            self.renderer = renderer
            addSubview(view)
        }
    }

    required init?(coder: NSCoder) { fatalError("Unsupported coder") }

    func update() {
        let context = HoverContext(event: displayedEvent, first: first, tree: tree, axis: axis, range: range, plot: plotFrame)
        if hoverContext != context {
            endHover()
            hoverContext = context
        }
        needsDisplay = true
        metal?.isHidden = blocks.isEmpty
        rebuildInstances()
        metal?.needsDisplay = true
    }

    override func layout() {
        super.layout()
        metal?.frame = plotFrame
        update()
    }

    private func visualRow(_ row: Int) -> CGFloat {
        if row == 0 { return 0 }
        return Self.heapHeight + CGFloat(tree.positions[row] - first) * Self.rowHeight
    }

    private func rebuildInstances() {
        guard let view = metal, let renderer, view.bounds.width > 0, view.bounds.height > 0 else { return }
        let scaleY = view.drawableSize.height / view.bounds.height
        let density = Double(view.drawableSize.width) / Double(range.width)
        renderer.rectangles = blocks.compactMap { block in
            guard block.row < tree.positions.count else { return nil }
            let position = tree.positions[block.row]
            guard let projected = axis.project(AddressRange(low: block.start, high: block.end)) else { return nil }
            let start = max(range.low, projected.low)
            let end = min(range.high, projected.high)
            guard end > start, block.row == 0 || (first..<first + visibleArenaRows).contains(position) else { return nil }
            let rowHeight = block.row == 0 ? Self.heapHeight : Self.rowHeight
            let barHeight: CGFloat = block.row == 0 ? 20 : 16
            let y = visualRow(block.row) + (rowHeight - barHeight) / 2
            guard y < plotFrame.height else { return nil }
            let style: SIMD4<Float> = block.live
                ? (block.row == 0 ? SIMD4(0.16, 0.81, 0.90, 1) : SIMD4(0.47, 0.83, 0.65, 1))
                : SIMD4(0, 0, 0, 0)
            return Rectangle(bounds: SIMD4(Float(Double(start - range.low) * density), Float(y * scaleY),
                                           Float(Double(end - start) * density), Float(barHeight * scaleY)), style: style)
        }
        renderer.historyCount = renderer.rectangles.prefix { $0.style.w == 0 }.count
    }

    private func line(_ a: CGPoint, _ b: CGPoint, dashed: Bool = false) {
        let path = NSBezierPath()
        path.move(to: a)
        path.line(to: b)
        path.lineWidth = 1
        if dashed { path.setLineDash([3, 4], count: 2, phase: 0) }
        Palette.line.setStroke()
        path.stroke()
    }

    private func sizeLabel(_ bytes: UInt64) -> String {
        var value = Double(bytes)
        for unit in ["B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"] {
            if value < 1024 {
                return value.formatted(.number.precision(.fractionLength(0...2))) + " " + unit
            }
            value /= 1024
        }
        return "\(bytes) B"
    }

    private func drawBreaks(base: CGFloat) {
        var previous = base - 8
        for offset in axis.breaks(in: range) {
            let x = base + width * CGFloat(Double(offset - range.low) / Double(range.width))
            guard x - previous >= 8 else { continue }
            line(CGPoint(x: x - 3, y: 36), CGPoint(x: x, y: 30))
            line(CGPoint(x: x + 1, y: 36), CGPoint(x: x + 4, y: 30))
            previous = x
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        Palette.background.setFill()
        bounds.fill()
        let divider = gutter + 0.5
        line(CGPoint(x: divider, y: 0), CGPoint(x: divider, y: bounds.height))
        "Mapped bytes".draw(at: CGPoint(x: 12, y: 7), withAttributes: [
            .font: NSFont.systemFont(ofSize: 12, weight: .medium), .foregroundColor: Palette.secondary,
        ])
        let base = plotFrame.minX
        line(CGPoint(x: base, y: 29.5), CGPoint(x: base + width, y: 29.5))
        let ticks = bounds.width < 700 ? 2 : 4
        for tick in 0...ticks {
            let x = base + width * CGFloat(tick) / CGFloat(ticks)
            let offset = range.width / UInt64(ticks) * UInt64(tick)
                + range.width % UInt64(ticks) * UInt64(tick) / UInt64(ticks)
            let label = sizeLabel(offset)
            let attrs: [NSAttributedString.Key: Any] = [.font: NSFont.monospacedSystemFont(ofSize: 12, weight: .medium),
                                                       .foregroundColor: Palette.secondary]
            let length = label.size(withAttributes: attrs).width
            let left = max(base, min(base + width - length, x - length / 2))
            label.draw(at: CGPoint(x: left, y: 7), withAttributes: attrs)
            line(CGPoint(x: x, y: 25), CGPoint(x: x, y: bounds.height), dashed: true)
        }
        drawBreaks(base: base)
        let visible = [0] + tree.visibleRows(first: first, count: visibleArenaRows)
        for row in visible {
            let y = Self.rulerHeight + visualRow(row)
            if y >= bounds.height { break }
            line(CGPoint(x: 0, y: y + 0.5), CGPoint(x: bounds.width, y: y + 0.5))
            let h = row == 0 ? Self.heapHeight : Self.rowHeight
            let style = NSMutableParagraphStyle()
            style.lineBreakMode = .byTruncatingMiddle
            let attributes: [NSAttributedString.Key: Any] = [
                .font: NSFont.systemFont(ofSize: row == 0 ? 15 : 12, weight: row == 0 ? .semibold : .regular),
                .foregroundColor: Palette.text, .paragraphStyle: style,
            ]
            let indent = min(CGFloat(tree.depths[row]) * 14, gutter * 0.45)
            labels[row].draw(in: CGRect(x: 12 + indent, y: y + (h - 17) / 2, width: gutter - 20 - indent, height: 19),
                             withAttributes: attributes)
        }
        if blocks.isEmpty && !plotMessage.isEmpty {
            let text = metal == nil ? "A Metal device is unavailable." : plotMessage
            text.draw(at: CGPoint(x: base + 12, y: Self.rulerHeight + 10), withAttributes: [
                .font: NSFont.systemFont(ofSize: 13), .foregroundColor: Palette.secondary,
            ])
        }
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let area = NSTrackingArea(rect: .zero, options: [.activeInKeyWindow, .inVisibleRect, .mouseMoved,
                                                        .mouseEnteredAndExited], owner: self, userInfo: nil)
        addTrackingArea(area)
        tracking = area
    }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func mouseEntered(with event: NSEvent) { scheduleHover(event) }
    override func mouseMoved(with event: NSEvent) { scheduleHover(event) }
    override func mouseExited(with event: NSEvent) { endHover() }
    override func mouseDown(with event: NSEvent) { scheduleHover(event) }

    private func endHover() {
        hoverTimer?.invalidate()
        hoverTimer = nil
        hoverID = UUID()
        tooltip.isHidden = true
    }

    private func scheduleHover(_ event: NSEvent) {
        endHover()
        let point = convert(event.locationInWindow, from: nil)
        guard let query = blockQuery(at: point) else { return }
        let id = hoverID
        hoverTimer = Timer.scheduledTimer(withTimeInterval: 0.42, repeats: false) { [weak self] _ in
            self?.onInspect?(query) { [weak self] details in
                guard let self, let details, self.hoverID == id,
                      let host = self.superview else { return }
                if self.tooltip.superview == nil { host.addSubview(self.tooltip, positioned: .above, relativeTo: nil) }
                self.tooltip.present(details, event: query.event, near: self.convert(point, to: host), in: host.bounds)
            }
        }
    }

    private func blockQuery(at point: CGPoint) -> BlockQuery? {
        guard let event = displayedEvent, !blocks.isEmpty, plotFrame.contains(point) else { return nil }
        let y = point.y - plotFrame.minY
        let heap = y < Self.heapHeight
        let position = heap ? 0 : first + Int((y - Self.heapHeight) / Self.rowHeight)
        guard position < tree.order.count, heap || position < first + visibleArenaRows else { return nil }
        let row = tree.order[position]
        let rowHeight = heap ? Self.heapHeight : Self.rowHeight
        let halfBar: CGFloat = heap ? 10 : 8
        guard abs(y - visualRow(row) - rowHeight / 2) < halfBar else { return nil }
        let scaled = Double((point.x - plotFrame.minX) / plotFrame.width) * Double(range.width)
        let offset = range.low + (scaled >= Double(range.width) ? range.width - 1 : UInt64(scaled))
        let address = axis.addresses(in: AddressRange(low: offset, high: offset + 1)).low
        return BlockQuery(event: event, row: row, address: address)
    }

    override func scrollWheel(with event: NSEvent) { onScroll?(event) }
    override func magnify(with event: NSEvent) { onMagnify?(event) }
}
