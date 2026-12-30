import Foundation

struct AddressAxis: Equatable {
    private struct Span: Equatable {
        let addresses: AddressRange
        let offset: UInt64
        var end: UInt64 { offset + addresses.width }
    }

    private let spans: [Span]
    let extent: AddressRange

    init(_ ranges: [AddressRange] = []) {
        var offset: UInt64 = 0
        spans = ranges.map { range in
            defer { offset += range.width }
            return Span(addresses: range, offset: offset)
        }
        extent = AddressRange(low: 0, high: max(1, offset))
    }

    func project(_ addresses: AddressRange) -> AddressRange? {
        let i = lowerBound { $0.addresses.high > addresses.low }
        guard i < spans.count else { return nil }
        let span = spans[i]
        guard span.addresses.low <= addresses.low, addresses.high <= span.addresses.high else { return nil }
        return AddressRange(low: span.offset + (addresses.low - span.addresses.low),
                            high: span.offset + (addresses.high - span.addresses.low))
    }

    func addresses(in viewport: AddressRange) -> AddressRange {
        guard !spans.isEmpty else { return extent }
        let first = spans[lowerBound { $0.end > viewport.low }]
        let last = spans[lowerBound { $0.end >= viewport.high }]
        return AddressRange(low: first.addresses.low + (viewport.low - first.offset),
                            high: last.addresses.low + (viewport.high - last.offset))
    }

    func viewport(for addresses: AddressRange) -> AddressRange? {
        let i = lowerBound { $0.addresses.high > addresses.low }
        let j = lowerBound { $0.addresses.high >= addresses.high }
        guard i < spans.count, j < spans.count, spans[i].addresses.low <= addresses.low,
              spans[j].addresses.low < addresses.high else { return nil }
        return AddressRange(low: spans[i].offset + (addresses.low - spans[i].addresses.low),
                            high: spans[j].offset + (addresses.high - spans[j].addresses.low))
    }

    func breaks(in viewport: AddressRange) -> [UInt64] {
        let first = lowerBound { $0.end > viewport.low }
        return spans.dropFirst(first + 1).prefix { $0.offset < viewport.high }.map(\.offset)
    }

    private func lowerBound(where contains: (Span) -> Bool) -> Int {
        var first = 0
        var last = spans.count
        while first < last {
            let middle = first + (last - first) / 2
            if contains(spans[middle]) { last = middle } else { first = middle + 1 }
        }
        return first
    }
}
