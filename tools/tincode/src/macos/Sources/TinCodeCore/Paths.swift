import Foundation

/// Absolute paths as text. Two canonical paths are equal only if they name the same file.
public enum Paths {
    /// The path without symbolic links and with the letter case on disk. Nil if nothing is there.
    public static func canonical(_ path: String) -> String? {
        guard let real = realpath(path, nil) else { return nil }
        defer { free(real) }
        let resolved = String(cString: real)
        let values = try? URL(fileURLWithPath: resolved).resourceValues(forKeys: [.canonicalPathKey])
        return values?.canonicalPath ?? resolved
    }

    /// Whether `path` is `folder` or inside it.
    public static func contains(_ folder: String, _ path: String) -> Bool {
        path == folder || path.hasPrefix(folder == "/" ? "/" : folder + "/")
    }

    public static func parent(_ path: String) -> String { (path as NSString).deletingLastPathComponent }
    public static func name(_ path: String) -> String { (path as NSString).lastPathComponent }
    public static func join(_ folder: String, _ name: String) -> String {
        (folder as NSString).appendingPathComponent(name)
    }

    /// The path and the folders around it.
    static func ancestry(_ path: String) -> some Sequence<String> {
        sequence(first: path) { $0 == "/" || $0.isEmpty ? nil : parent($0) }
    }

    static func checkOverlap(of folder: String, with others: [String]) throws {
        guard let other = others.first(where: { contains($0, folder) || contains(folder, $0) }) else { return }
        let (inner, outer) = contains(other, folder) ? (folder, other) : (other, folder)
        throw Problem("\(inner) is inside \(outer). A workspace can't have both.")
    }

    /// A path as language servers write it.
    static func uri(_ path: String, isFolder: Bool = false) -> String {
        URL(fileURLWithPath: path, isDirectory: isFolder).absoluteString
    }

    /// The path in a URI. Nil if that doesn't name a file.
    static func path(uri: Any) -> String? {
        (uri as? String).flatMap(URL.init(string:)).flatMap { $0.isFileURL ? $0.path : nil }
    }

    /// `path` after `old` was renamed to `new`. Nil if that doesn't affect it.
    static func moved(_ path: String, from old: String, to new: String) -> String? {
        contains(old, path) ? new + path.dropFirst(old.count) : nil
    }
}

/// An error with a message for the reader.
public struct Problem: LocalizedError, Equatable {
    public let errorDescription: String?

    init(_ message: String) { errorDescription = message }

    static func taken(_ name: String) -> Problem { Problem("There is already a file or folder named \(name).") }

    /// The last error of a system call.
    static func system(_ action: String) -> Problem { Problem("\(action): \(String(cString: strerror(errno)))") }
}
