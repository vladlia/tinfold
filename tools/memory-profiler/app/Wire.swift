import Foundation

struct AddressRange: Equatable {
    var low: UInt64
    var high: UInt64
    var width: UInt64 { high - low }
}

struct TraceInfo {
    let events: Int
    let axis: AddressAxis
    let complete: Bool
    let consumed: UInt64
    let labels: [String]
    let tree: ArenaTree
}

struct MemoryBlock {
    let row: Int
    let start: UInt64
    let end: UInt64
    let live: Bool
}

struct Activity {
    let number: Int
    let operation: UInt64
    let row: Int
    let arena: UInt64
    let address: UInt64
    let bytes: UInt64
    let time: UInt64

    var operationName: String {
        switch operation {
        case 0: return "ALLOC"
        case 1: return "FREE"
        case 2: return "ARENA CREATE"
        case 3: return "ARENA ALLOC"
        case 4: return "ARENA RESET"
        case 5: return "ARENA DESTROY"
        default: return "—"
        }
    }
}

struct MemoryFrame {
    var blocks: [MemoryBlock] = []
    var activities: [Activity] = []
}

struct BlockQuery {
    let event: Int
    let row: Int
    let address: UInt64
}

struct LifetimeEvent {
    let number: Int
    let operation: UInt64
    let elapsed: UInt64
    let source: String
}

struct BlockDetails {
    let id: UInt64
    let arena: UInt64
    let addresses: AddressRange
    let owner: String
    let allocation: LifetimeEvent
    let release: LifetimeEvent?
}

struct FrameRequest: Equatable {
    let event: Int
    let visualFirst: Int
    let rows: Range<Int>
    let range: AddressRange
    let addresses: AddressRange
}

enum EngineError: LocalizedError {
    case badResponse
    case closed

    var errorDescription: String? {
        switch self {
        case .badResponse: return "The replay engine returned an invalid response."
        case .closed: return "The replay engine closed the trace. Check that the file is a Tinfold memory trace."
        }
    }
}

private struct WireReader {
    let data: Data
    var offset = 0

    mutating func word() throws -> UInt64 {
        guard data.count - offset >= 8 else { throw EngineError.badResponse }
        defer { offset += 8 }
        return data.withUnsafeBytes { UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: offset, as: UInt64.self)) }
    }

    mutating func count() throws -> Int {
        guard let count = Int(exactly: try word()) else { throw EngineError.badResponse }
        return count
    }

    mutating func label() throws -> String {
        let count = try count()
        guard count <= data.count - offset else { throw EngineError.badResponse }
        defer { offset += count }
        return String(decoding: data[offset..<offset + count], as: UTF8.self)
    }
}

final class ReplayEngine {
    private let process = Process()
    private let requests = Pipe()
    private let responses = Pipe()
    private let file: FileHandle
    let initialInfo: TraceInfo
    private var currentInfo: TraceInfo

    init(executable: URL, trace: URL) throws {
        file = try FileHandle(forReadingFrom: trace)
        process.executableURL = executable
        process.arguments = [trace.path]
        process.standardInput = requests
        process.standardOutput = responses
        try process.run()
        do {
            let info = try Self.metadata(responses.fileHandleForReading)
            initialInfo = info
            currentInfo = info
        } catch {
            try? requests.fileHandleForWriting.close()
            if process.isRunning { process.terminate() }
            throw error
        }
    }

    deinit {
        try? requests.fileHandleForWriting.close()
        if process.isRunning { process.terminate() }
    }

    private static func metadata(_ pipe: FileHandle) throws -> TraceInfo {
        var reader = WireReader(data: try receive(pipe))
        let events = try reader.count()
        let range = AddressRange(low: try reader.word(), high: try reader.word())
        let complete = try reader.word() == 1
        let consumed = try reader.word()
        let count = try reader.count()
        guard range.high > range.low, count > 0, count <= (reader.data.count - reader.offset) / 8 else {
            throw EngineError.badResponse
        }
        var labels: [String] = []
        for _ in 0..<count { labels.append(try reader.label()) }
        let spanCount = try reader.count()
        guard labels.first == "Heap", count <= (reader.data.count - reader.offset) / 16,
              spanCount <= (reader.data.count - reader.offset - count * 16) / 16 else {
            throw EngineError.badResponse
        }
        var spans: [AddressRange] = []
        spans.reserveCapacity(spanCount)
        for _ in 0..<spanCount {
            let low = try reader.word(), high = try reader.word()
            guard low >= range.low, high <= range.high, low < high,
                  spans.last.map({ $0.high < low }) ?? true else { throw EngineError.badResponse }
            spans.append(AddressRange(low: low, high: high))
        }
        var parents: [Int] = []
        var depths: [Int] = []
        for row in labels.indices {
            let parent = try reader.count()
            let depth = try reader.count()
            guard parent == 0 || parent < row, depth <= events, row != 0 || depth == 0 else { throw EngineError.badResponse }
            parents.append(parent)
            depths.append(depth)
        }
        guard reader.offset == reader.data.count else { throw EngineError.badResponse }
        return TraceInfo(events: events, axis: AddressAxis(spans), complete: complete, consumed: consumed,
                         labels: labels, tree: ArenaTree(parents: parents, depths: depths))
    }

    // Called on the same serial queue as frame requests.
    func pull() throws -> TraceInfo? {
        guard !currentInfo.complete else { return nil }
        let end = try file.seekToEnd()
        guard end >= currentInfo.consumed, end - currentInfo.consumed >= 64 else { return nil }
        let available = min(end - currentInfo.consumed, 1024 * 1024)
        try file.seek(toOffset: currentInfo.consumed)
        guard let chunk = try file.read(upToCount: Int(available / 64 * 64)) else { return nil }
        let size = chunk.count / 64 * 64
        guard size != 0 else { return nil }
        var message = Self.message([0, UInt64(size), 0, 0, 0, 0])
        message.append(chunk.prefix(size))
        try requests.fileHandleForWriting.write(contentsOf: message)
        let updated = try Self.metadata(responses.fileHandleForReading)
        guard updated.consumed == currentInfo.consumed + UInt64(size),
              updated.events >= currentInfo.events, updated.labels.starts(with: currentInfo.labels) else {
            throw EngineError.badResponse
        }
        currentInfo = updated
        return updated
    }

    private static func message(_ values: [UInt64]) -> Data {
        values.map { $0.littleEndian }.withUnsafeBytes { Data($0) }
    }

    func frame(_ request: FrameRequest) throws -> MemoryFrame {
        let message = Self.message([40, UInt64(request.event), UInt64(request.rows.lowerBound), UInt64(request.rows.upperBound),
                                    request.addresses.low, request.addresses.high])
        try requests.fileHandleForWriting.write(contentsOf: message)
        var reader = WireReader(data: try Self.receive(responses.fileHandleForReading))
        let blockCount = try reader.count()
        let activityCount = try reader.count()
        guard blockCount <= (reader.data.count - 16) / 32, activityCount <= 7,
              16 + blockCount * 32 + activityCount * 56 == reader.data.count else { throw EngineError.badResponse }
        var frame = MemoryFrame()
        frame.blocks.reserveCapacity(blockCount)
        for _ in 0..<blockCount {
            let row = try reader.count(), start = try reader.word(), end = try reader.word()
            let live = try reader.word()
            guard row < currentInfo.labels.count, start < end, live <= 1 else { throw EngineError.badResponse }
            frame.blocks.append(MemoryBlock(row: row, start: start, end: end, live: live == 1))
        }
        for _ in 0..<activityCount {
            let activity = Activity(number: try reader.count(), operation: try reader.word(),
                                    row: try reader.count(), arena: try reader.word(), address: try reader.word(),
                                    bytes: try reader.word(), time: try reader.word())
            guard activity.row < currentInfo.labels.count else { throw EngineError.badResponse }
            frame.activities.append(activity)
        }
        return frame
    }

    func inspect(_ query: BlockQuery) throws -> BlockDetails? {
        let message = Self.message([1, UInt64(query.event), UInt64(query.row), query.address, 0, 0])
        try requests.fileHandleForWriting.write(contentsOf: message)
        var reader = WireReader(data: try Self.receive(responses.fileHandleForReading))
        let found = try reader.word()
        let endEvent = try reader.count()
        if found == 0, endEvent == 0, reader.offset == reader.data.count { return nil }
        guard found == 1 else { throw EngineError.badResponse }
        let id = try reader.word(), arena = try reader.word()
        let addresses = AddressRange(low: try reader.word(), high: try reader.word())
        let owner = try reader.label()
        let allocation = try Self.lifetimeEvent(&reader)
        let release = endEvent == 0 ? nil : try Self.lifetimeEvent(&reader)
        guard addresses.low <= query.address, query.address < addresses.high,
              allocation.number > 0, allocation.number <= query.event,
              release.map({ $0.number == endEvent && $0.number > allocation.number }) ?? true,
              reader.offset == reader.data.count else { throw EngineError.badResponse }
        return BlockDetails(id: id, arena: arena, addresses: addresses, owner: owner,
                            allocation: allocation, release: release)
    }

    private static func lifetimeEvent(_ reader: inout WireReader) throws -> LifetimeEvent {
        LifetimeEvent(number: try reader.count(), operation: try reader.word(),
                      elapsed: try reader.word(), source: try reader.label())
    }

    private static func read(_ file: FileHandle, count: Int) throws -> Data {
        var data = Data()
        data.reserveCapacity(count)
        while data.count < count {
            guard let chunk = try file.read(upToCount: count - data.count), !chunk.isEmpty else {
                throw EngineError.closed
            }
            data.append(chunk)
        }
        return data
    }

    private static func receive(_ file: FileHandle) throws -> Data {
        var reader = WireReader(data: try read(file, count: 8))
        let size = try reader.count()
        guard size >= 16, size <= 128 * 1024 * 1024 else { throw EngineError.badResponse }
        return try read(file, count: size)
    }
}
