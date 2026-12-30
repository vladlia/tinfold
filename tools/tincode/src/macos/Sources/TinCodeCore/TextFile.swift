import CryptoKit
import Foundation

/// The text of a file, and what it takes to write it back without changing anything else.
struct TextFile: Sendable {
    /// Which content a file had, to find out whether another program has changed it.
    struct Version: Equatable, Sendable {
        /// Tells cheaply that nothing has changed.
        let stamp: Stamp
        let hash: SHA256Digest
    }

    struct Stamp: Equatable, Sendable {
        private let device, inode, size, modified, changed: Int64

        init?(_ path: String) {
            var info = stat()
            guard stat(path, &info) == 0 else { return nil }
            self.init(info)
        }

        init(_ info: stat) {
            func nanoseconds(_ time: timespec) -> Int64 { Int64(time.tv_sec) * 1_000_000_000 + Int64(time.tv_nsec) }
            device = Int64(info.st_dev)
            inode = Int64(bitPattern: info.st_ino)
            size = info.st_size
            modified = nanoseconds(info.st_mtimespec)
            changed = nanoseconds(info.st_ctimespec)
        }
    }

    /// How the text is stored. The editor sees only `\n`, unless the line ends are mixed.
    struct Format: Equatable, Sendable {
        var hasCRLF = false
        var hasByteOrderMark = false
    }

    static let editableSize = 10_000_000
    static let readableSize = 256_000_000

    let text: String
    let format: Format
    let version: Version
    /// Why the text can't be edited, or nil.
    let readOnly: String?

    /// The bytes of a file, before anyone needs the text.
    struct Contents {
        let path: String
        let data: Data
        let version: Version
    }

    init(path: String) throws { try self.init(Self.read(path)) }

    init(_ contents: Contents) throws {
        let path = contents.path, data = contents.data
        version = contents.version
        var bytes = data[...]
        var format = Format()
        if bytes.starts(with: [0xEF, 0xBB, 0xBF]) {
            format.hasByteOrderMark = true
            bytes = bytes.dropFirst(3)
        }
        if bytes.starts(with: [0xFF, 0xFE]) || bytes.starts(with: [0xFE, 0xFF]),
            let text = String(data: data, encoding: .utf16)
        {
            self.text = text
            readOnly = "This file is UTF-16. TinCode edits only UTF-8."
        } else if bytes.has(0) {
            throw Problem("\(Paths.name(path)) isn't a text file.")
        } else if let text = String(validating: bytes, as: UTF8.self) {
            // Mixed line ends stay in the text, so that saving keeps each of them.
            format.hasCRLF = bytes.has(13) && bytes.endsEachLineWithCRLF
            self.text = format.hasCRLF ? text.replacingOccurrences(of: "\r\n", with: "\n") : text
            readOnly = data.count > Self.editableSize ? "This file is larger than 10 MB." : nil
        } else {
            text = String(data: bytes, encoding: .windowsCP1252) ?? String(data: bytes, encoding: .isoLatin1) ?? ""
            readOnly = "This file isn't UTF-8."
        }
        self.format = format
    }

    /// Reads until the file has stayed the same during a read.
    static func read(_ path: String) throws -> Contents {
        for _ in 0..<5 {
            var info = stat()
            guard stat(path, &info) == 0 else { throw Problem.system("Can't open \(Paths.name(path))") }
            guard info.st_mode & S_IFMT == S_IFREG else { throw Problem("\(Paths.name(path)) isn't a file.") }
            guard info.st_size <= readableSize else { throw Problem("\(Paths.name(path)) is too large to open.") }
            let stamp = Stamp(info)
            let data = try Data(contentsOf: URL(fileURLWithPath: path))
            if Stamp(path) == stamp {
                return Contents(
                    path: path, data: data, version: Version(stamp: stamp, hash: SHA256.hash(data: data)))
            }
        }
        throw Problem("\(Paths.name(path)) keeps changing.")
    }

    /// The version on disk now. Reads the file only if its stamp differs from the one of `known`.
    /// Nil if there is no file.
    static func version(of path: String, known: Version) throws -> Version? {
        guard let stamp = try stamp(of: path) else { return nil }
        return stamp == known.stamp ? known : try read(path).version
    }

    /// Nil if there is no file.
    static func stamp(of path: String) throws -> Stamp? {
        if let stamp = Stamp(path) { return stamp }
        if errno == ENOENT || errno == ENOTDIR { return nil }
        throw Problem.system("Can't read \(Paths.name(path))")
    }

    /// Replaces the file in one step, so that a crash leaves the old or the new text.
    /// Keeps its permissions and extended attributes. Returns nil if `isCurrent` says that the file has changed.
    static func write(
        _ text: String, _ format: Format, to path: String, if isCurrent: () -> Bool = { true }
    ) throws -> Version? {
        // The file can have become a symbolic link, and the rename below would replace the link.
        let path = Paths.canonical(path) ?? path
        let name = Paths.name(path), exists = access(path, F_OK) == 0
        // Renaming would replace even a file that is locked against writing.
        guard !exists || access(path, W_OK) == 0 else { throw Problem.system("Can't save \(name)") }
        var data = Data(format.hasByteOrderMark ? [0xEF, 0xBB, 0xBF] : [])
        data.append(contentsOf: (format.hasCRLF ? text.replacingOccurrences(of: "\n", with: "\r\n") : text).utf8)

        let temporary = Paths.join(Paths.parent(path), ".tincode-\(UUID().uuidString)")
        let file = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0o666)
        guard file >= 0 else { throw Problem.system("Can't save \(name)") }
        var done = false
        defer {
            close(file)
            if !done { unlink(temporary) }
        }
        if exists, copyfile(path, temporary, nil, copyfile_flags_t(COPYFILE_METADATA)) != 0 {
            throw Problem.system("Can't keep the permissions of \(name)")
        }
        try data.withUnsafeBytes { bytes in
            var start = 0
            while start < bytes.count {
                let count = Darwin.write(file, bytes.baseAddress! + start, bytes.count - start)
                guard count > 0 || errno == EINTR else { throw Problem.system("Can't save \(name)") }
                start += max(count, 0)
            }
        }
        // An empty text writes nothing, and the time is still the copied one.
        futimens(file, nil)
        guard fsync(file) == 0 else { throw Problem.system("Can't save \(name)") }
        // Ask as late as possible, because writing takes a while.
        guard isCurrent() else { return nil }
        guard rename(temporary, path) == 0 else { throw Problem.system("Can't save \(name)") }
        done = true
        // By now, `path` can already be the file of another program.
        var info = stat()
        guard fstat(file, &info) == 0 else { throw Problem.system("Can't read \(name)") }
        return Version(stamp: Stamp(info), hash: SHA256.hash(data: data))
    }
}

extension Data {
    /// Much faster than `contains`, which goes through `Data` for each byte.
    func has(_ byte: UInt8) -> Bool {
        withUnsafeBytes { bytes in bytes.baseAddress.map { memchr($0, Int32(byte), bytes.count) != nil } ?? false }
    }

    /// Whether no line feed or carriage return stands alone.
    fileprivate var endsEachLineWithCRLF: Bool {
        withUnsafeBytes { bytes in
            var last: UInt8 = 0
            for byte in bytes {
                if (byte == 10) != (last == 13) { return false }
                last = byte
            }
            return last != 13
        }
    }
}
