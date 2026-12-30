import EditorModels

/// The places where the reader has been, in all files of a window.
struct History {
    struct Place: Equatable {
        var path: String
        var position: EditorPosition
    }

    private(set) var places: [Place] = []
    private var index = -1
    private static let limit = 100
    /// A shorter move changes the present place instead of adding one.
    private static let farMove = 10

    var canGoBack: Bool { index > 0 }
    var canGoForward: Bool { index + 1 < places.count }

    /// After each move of the cursor. A jump is a place of its own, even if it isn't far.
    mutating func visit(_ place: Place, isJump: Bool = false) {
        if places.indices.contains(index) {
            let last = places[index]
            if last == place { return }
            if !isJump, last.path == place.path, abs(last.position.line - place.position.line) < Self.farMove {
                return places[index] = place
            }
        }
        places.removeSubrange((index + 1)...)
        places.append(place)
        places.removeFirst(max(0, places.count - Self.limit))
        index = places.count - 1
    }

    /// Goes back with -1, or forward with 1. Nil if there is no such place.
    mutating func go(_ offset: Int) -> Place? {
        guard places.indices.contains(index + offset) else { return nil }
        index += offset
        return places[index]
    }

    /// Drops the present place, whose file is gone, after going there with `offset`.
    mutating func drop(after offset: Int) {
        places.remove(at: index)
        index -= max(offset, 0)
    }

    mutating func moved(_ old: String, to new: String) {
        for index in places.indices { places[index].path = Paths.moved(places[index].path, from: old, to: new) ?? places[index].path }
    }
}
