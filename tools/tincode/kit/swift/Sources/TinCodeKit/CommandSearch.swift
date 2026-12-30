/// Positions refer to characters in the command label, including spaces.
struct CommandMatch<Command: Shortcut> {
    let command: Command
    let positions: [Int]
    private let rank: Int

    static func search(_ query: String, in commands: [Command]) -> [Self] {
        let terms = query.lowercased().split(whereSeparator: \.isWhitespace)
        let phrase = terms.joined(separator: " ")
        return commands.compactMap { command -> Self? in
            let label = command.label.lowercased()
            func result(_ rank: Int, _ positions: [Int]) -> Self {
                Self(command: command, positions: positions, rank: rank)
            }
            if terms.isEmpty { return result(0, []) }
            if label == phrase { return result(0, Array(0..<label.count)) }
            let words = label.split(separator: " ")
            guard terms.count <= words.count else { return nil }
            let starts = words.map { label.distance(from: label.startIndex, to: $0.startIndex) }
            if let order = prefixes(terms[...], words, []) {
                let hits = zip(terms, order).flatMap { term, index in
                    starts[index]..<(starts[index] + term.count)
                }
                let rank = label.hasPrefix(phrase) ? 1 : order == order.sorted() ? 2 : 3
                return result(rank, hits.sorted())
            }
            guard terms.count == 1 else { return nil }
            if let initials = subsequence(phrase, in: words.compactMap(\.first)) {
                return result(4, initials.map { starts[$0] })
            }
            guard let hits = subsequence(phrase, in: label), let first = hits.first, let last = hits.last else { return nil }
            return result(5 + last - first, hits)
        }.sorted {
            if $0.rank != $1.rank { return $0.rank < $1.rank }
            return !terms.isEmpty && $0.command.label.count < $1.command.label.count
        }
    }

    // Try label order first. A short prefix can also fit a later word ("f find").
    private static func prefixes(_ terms: ArraySlice<Substring>, _ words: [Substring], _ used: [Int]) -> [Int]? {
        guard let term = terms.first else { return used }
        for i in words.indices where !used.contains(i) && words[i].hasPrefix(term) {
            if let order = prefixes(terms.dropFirst(), words, used + [i]) { return order }
        }
        return nil
    }

    private static func subsequence(_ query: String, in letters: some Sequence<Character>) -> [Int]? {
        var remaining = query[...], hits: [Int] = []
        for (i, letter) in letters.enumerated() where letter == remaining.first {
            hits.append(i)
            remaining.removeFirst()
            if remaining.isEmpty { return hits }
        }
        return nil
    }
}
