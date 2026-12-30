import EditorModels
import Foundation
import Testing

@testable import TinCodeCore

@MainActor @Test func savingKeepsEverythingButTheText() throws {
    let project = try Project(["real/a.sh": "one\r\ntwo\r\n"])
    let path = project.path("real/a.sh"), link = project.path("link.sh")
    chmod(path, 0o751)
    #expect(setxattr(path, "tincode.test", "x", 1, 0, 0) == 0)
    symlink(path, link)
    let canonical = try #require(Paths.canonical(link))
    #expect(canonical == path)

    let file = try TextFile(path: canonical)
    #expect(file.text == "one\ntwo\n")
    _ = try TextFile.write("three\n", file.format, to: canonical)
    #expect(try project.read("real/a.sh") == "three\r\n")
    var info = stat()
    #expect(lstat(link, &info) == 0 && info.st_mode & S_IFMT == S_IFLNK)
    #expect(stat(path, &info) == 0 && info.st_mode & 0o777 == 0o751)
    #expect(getxattr(path, "tincode.test", nil, 0, 0, 0) == 1)
    #expect(try FileManager.default.contentsOfDirectory(atPath: project.path("real")) == ["a.sh"])
}

@MainActor @Test(arguments: ["a\r\nb\nc\rd", "\u{FEFF}a\n", "é\u{301}🦊\n", "", "no end"])
func anUnchangedTextIsWrittenBackExactly(text: String) throws {
    let project = try Project(["a.txt": text])
    let file = try TextFile(path: project.path("a.txt"))
    _ = try TextFile.write(file.text, file.format, to: project.path("a.txt"))
    #expect(try Data(contentsOf: URL(fileURLWithPath: project.path("a.txt"))) == Data(text.utf8))
}

@MainActor @Test func onlyModestUTF8CanBeEdited() throws {
    let project = try Project()
    try project.write("latin.txt", Data([0x63, 0x61, 0x66, 0xE9]))
    try project.write("wide.txt", "hé".data(using: .utf16)!)
    try project.write("large.txt", Data(repeating: 97, count: TextFile.editableSize + 1))
    try project.write("binary", Data([1, 0, 2]))
    let latin = try TextFile(path: project.path("latin.txt"))
    #expect(latin.text == "café" && latin.readOnly != nil)
    let wide = try TextFile(path: project.path("wide.txt"))
    #expect(wide.text == "hé" && wide.readOnly != nil)
    #expect(try TextFile(path: project.path("large.txt")).readOnly != nil)
    #expect(throws: Problem.self) { try TextFile(path: project.path("binary")) }
    #expect(throws: Problem.self) { try TextFile(path: project.folder) }
}

/// Another program can replace an open file with a link to a file with the same text.
@MainActor @Test func savingFollowsANewLink() throws {
    let project = try Project(["a.txt": "one", "real.txt": "one"])
    let path = project.path("a.txt"), format = try TextFile(path: path).format
    unlink(path)
    symlink(project.path("real.txt"), path)
    _ = try TextFile.write("two", format, to: path)
    #expect(try project.read("real.txt") == "two")
    #expect(try FileManager.default.destinationOfSymbolicLink(atPath: path) == project.path("real.txt"))
}

@MainActor @Test func aLongNameCanBeSaved() throws {
    let name = String(repeating: "n", count: 255), project = try Project([name: "one"])
    _ = try TextFile.write("two", TextFile(path: project.path(name)).format, to: project.path(name))
    #expect(try project.read(name) == "two")
}

/// Git itself says what is ignored.
@MainActor @Test func ignoresTheSameFilesAsGit() throws {
    let files = [
        "a.log", "keep.log", "sub/a.log", "sub/keep.log", "sub/only/x", "only/x", "build/x", "sub/build/x", "build.txt",
        "docs/a/b/c.pdf", "docs/c.pdf", "docs/a/c.txt", "x1.o", "xa.o", "#note", "back\\slash", "space ", "deep/q/r/s",
        "deep/s", "sub/deeper/z.tmp", "z.tmp", "vendor/lib/a", "vendor/keep/a",
    ]
    let project = try Project(Dictionary(uniqueKeysWithValues: files.map { ($0, "") }))
    try project.write(
        ".gitignore",
        "# comment\n*.log\n!keep.log\n/only/\nbuild/\ndocs/**/*.pdf\nx[0-9].o\n\\#note\nspace\\ \n**/s\nvendor/*\n!vendor/keep\r\n")
    try project.write("sub/.gitignore", "keep.log\n*.tmp\n!deeper/z.tmp\n")
    func git(_ arguments: [String], input: String = "") throws -> Set<String> {
        let process = Process(), output = Pipe(), stdin = Pipe()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/git")
        process.arguments = ["-C", project.folder, "-c", "core.excludesFile=/dev/null"] + arguments
        process.standardOutput = output
        process.standardInput = stdin
        try process.run()
        stdin.fileHandleForWriting.write(Data(input.utf8))
        try stdin.fileHandleForWriting.close()
        let data = output.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return Set(String(decoding: data, as: UTF8.self).split(separator: "\0").map(String.init))
    }
    _ = try git(["init", "-q"])
    let expected = try git(["check-ignore", "-z", "--stdin"], input: files.joined(separator: "\0"))
    #expect(expected.count > 8)

    for root in ["", "sub"] {
        let ignore = Ignore(root: root.isEmpty ? project.folder : project.path(root))
        for file in files where file.hasPrefix(root) {
            // The tree stops at an ignored folder, so each folder on the way counts.
            let names = file.split(separator: "/", omittingEmptySubsequences: false)
            let isIgnored = names.indices.contains { index in
                let path = names[...index].joined(separator: "/")
                return ignore.excludes(project.path(path), isFolder: index < names.count - 1)
            }
            #expect(isIgnored == expected.contains(file), "\(file) from \(root)")
        }
    }
}
