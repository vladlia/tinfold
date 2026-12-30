import SwiftUI

extension EnvironmentValues {
    @Entry var interfaceScale: CGFloat = 1
}

extension View {
    public func zoomed(by scale: CGFloat) -> some View {
        precondition(scale.isFinite && scale > 0)
        return ZoomLayout(scale: scale) {
            ZStack { self }.scaleEffect(scale, anchor: .topLeading)
        }
        .environment(\.interfaceScale, scale)
    }
}

// Give native split views and the editor the logical viewport before scaling their contents.
private struct ZoomLayout: Layout {
    let scale: CGFloat

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let size = subviews[0].sizeThatFits(logical(proposal))
        return CGSize(width: size.width * scale, height: size.height * scale)
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        subviews[0].place(at: bounds.origin, anchor: .topLeading, proposal: logical(ProposedViewSize(bounds.size)))
    }

    private func logical(_ size: ProposedViewSize) -> ProposedViewSize {
        ProposedViewSize(width: size.width.map { $0 / scale }, height: size.height.map { $0 / scale })
    }
}
