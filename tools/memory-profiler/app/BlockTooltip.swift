import AppKit

final class BlockTooltip: NSView {
    private var text = NSAttributedString()
    private let drawing: NSString.DrawingOptions = [.usesLineFragmentOrigin, .usesFontLeading]

    override var isFlipped: Bool { true }

    override init(frame: NSRect) {
        super.init(frame: frame)
        wantsLayer = true
        layer?.backgroundColor = Palette.panel.cgColor
        layer?.borderColor = Palette.secondary.cgColor
        layer?.borderWidth = 1
        layer?.cornerRadius = 6
        setAccessibilityElement(true)
        setAccessibilityRole(.staticText)
        isHidden = true
    }

    required init?(coder: NSCoder) { fatalError("Unsupported coder") }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func draw(_ dirtyRect: NSRect) {
        text.draw(with: bounds.insetBy(dx: 12, dy: 10), options: drawing)
    }

    func present(_ block: BlockDetails, event: Int, near point: CGPoint, in bounds: CGRect) {
        let isFreed = block.release.map { $0.number <= event } ?? false
        let kind = block.allocation.operation == 3 ? "Arena allocation"
            : (block.arena == 0 ? "Heap allocation" : "Arena backing chunk")
        let heading = (isFreed ? "Freed" : "Live") + " · " + kind
        var lines = [
            String(format: "Start  0x%016llX", block.addresses.low),
            String(format: "End    0x%016llX (exclusive)", block.addresses.high),
            "Size   \(block.addresses.width.formatted()) bytes",
        ]
        if block.allocation.operation != 3 { lines.append("Allocation ID  #\(block.id)") }
        if block.arena != 0 { lines.append("Arena  #\(block.arena) · \(block.owner)") }
        lines.append(lifetimeLine("Allocated", block.allocation))
        if let release = block.release {
            let action = release.operation == 5 ? "Arena closed" : "Freed"
            lines.append(lifetimeLine(action + (isFreed ? "" : " later"), release))
            if release.elapsed >= block.allocation.elapsed {
                lines.append("Lifetime  \((release.elapsed - block.allocation.elapsed).formatted()) ns")
            }
        } else {
            lines.append("Release event  —")
        }
        show(heading: heading, lines: lines, near: point, in: bounds)
    }

    private func lifetimeLine(_ label: String, _ event: LifetimeEvent) -> String {
        "\(label)  #\(event.number.formatted()) · +\(event.elapsed.formatted()) ns\n  \(event.source)"
    }

    private func show(heading: String, lines: [String], near point: CGPoint, in bounds: CGRect) {
        let content = NSMutableAttributedString(string: heading + "\n", attributes: [
            .font: NSFont.systemFont(ofSize: 13, weight: .semibold), .foregroundColor: Palette.text,
        ])
        content.append(NSAttributedString(string: lines.joined(separator: "\n"), attributes: [
            .font: NSFont.monospacedSystemFont(ofSize: 11, weight: .regular), .foregroundColor: Palette.text,
        ]))
        let preferred = content.boundingRect(with: CGSize(width: 20_000, height: 20_000),
                                            options: drawing)
        let width = min(540, bounds.width - 42, ceil(preferred.width) + 2)
        let measured = content.boundingRect(with: CGSize(width: width, height: 20_000), options: drawing)
        let size = CGSize(width: width + 24, height: ceil(measured.height) + 24)
        let x = max(bounds.minX + 6, min(point.x + 14, bounds.maxX - size.width - 6))
        let below = point.y + 14
        let y = below + size.height < bounds.maxY - 6 ? below : max(bounds.minY + 6, point.y - size.height - 10)
        frame = CGRect(origin: CGPoint(x: x, y: y), size: size)
        text = content
        setAccessibilityValue(content.string)
        isHidden = false
        needsDisplay = true
    }
}
