struct ArenaTree: Equatable {
    let order: [Int]
    let positions: [Int]
    let depths: [Int]

    init(parents: [Int] = [0], depths: [Int] = [0]) {
        self.depths = depths
        var children = Array(repeating: [Int](), count: parents.count)
        for row in parents.indices.dropFirst() {
            children[parents[row]].append(row)
        }
        var pending = [0]
        var order: [Int] = []
        var positions = Array(repeating: 0, count: parents.count)
        while let row = pending.popLast() {
            positions[row] = order.count
            order.append(row)
            pending.append(contentsOf: children[row].reversed())
        }
        self.order = order
        self.positions = positions
    }

    func visibleRows(first: Int, count: Int) -> ArraySlice<Int> {
        let start = min(first, order.count)
        return order[start..<min(order.count, start + count)]
    }

    // The engine's row IDs stay stable as live capture adds descendants.
    func bounds(first: Int, count: Int) -> Range<Int> {
        let rows = visibleRows(first: first, count: count)
        guard let low = rows.min(), let high = rows.max() else { return 1..<1 }
        return low..<high + 1
    }
}
