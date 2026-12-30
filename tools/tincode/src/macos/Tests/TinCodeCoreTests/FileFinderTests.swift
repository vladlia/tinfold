import Foundation
import Testing

@testable import TinCodeCore

@Suite struct FileFinderTests {
    @MainActor @Test func listsFilesRespectingGitignoreAndShowsIgnored() async throws {
        let project = try Project([
            ".gitignore": "*.log\nbuild/\n",
            ".git/config": "",
            ".DS_Store": "",
            "README.md": "",
            "debug.log": "",
            "build/output.bin": "",
            "src/main.tin": "",
            "src/sub/util.tin": "",
        ])
        let workspace = try project.workspace()
        let visible = await workspace.files()
        #expect(visible.map(\.relative) == [".gitignore", "README.md", "src/main.tin", "src/sub/util.tin"])
        #expect(visible.first { $0.name == "README.md" }?.folder == "")
        #expect(visible.first { $0.name == "util.tin" }?.folder == "src/sub")

        workspace.showsIgnored = true
        let all = await workspace.files()
        #expect(all.map(\.relative) == [
            ".gitignore", "build/output.bin", "debug.log", "README.md", "src/main.tin", "src/sub/util.tin",
        ])
    }

    @MainActor @Test func handlesMultipleRootsAndSkipsSymlinkLoops() async throws {
        let project = try Project([
            "app/src/main.tin": "",
            "app/README.md": "",
            "lib/util.tin": "",
        ])
        symlink(project.path("app"), project.path("app/src/loop"))
        symlink(project.path("lib/util.tin"), project.path("app/linked.tin"))
        let workspace = try project.workspace("app")
        try workspace.addRoot(project.path("lib"))
        let files = await workspace.files()
        #expect(files.map(\.relative) == [
            "app/linked.tin", "app/README.md", "app/src/main.tin", "lib/util.tin",
        ])
        #expect(files.first { $0.relative == "lib/util.tin" }?.folder == "lib")
    }

    @Test func ranksMatchesByFilenameAndBoundaries() {
        let files = [
            QuickOpenFile(path: "/r/src/window/model_notes.txt", relative: "src/window/model_notes.txt"),
            QuickOpenFile(path: "/r/src/WindowModel.swift", relative: "src/WindowModel.swift"),
            QuickOpenFile(path: "/r/src/main.tin", relative: "src/main.tin"),
            QuickOpenFile(path: "/r/compiler/src/main.tin", relative: "compiler/src/main.tin"),
            QuickOpenFile(path: "/r/src/domain.tin", relative: "src/domain.tin"),
        ]

        // CamelCase boundary in filename beats path match.
        let wm = FileFinder.match("wm", in: files)
        #expect(wm.first?.name == "WindowModel.swift")

        // Prefix/exact filename beats substring in filename.
        let main = FileFinder.match("main.tin", in: files)
        #expect(main.prefix(2).map(\.relative) == ["src/main.tin", "compiler/src/main.tin"])

        // Path query narrows by folder.
        let compilerMain = FileFinder.match("comp/main", in: files)
        #expect(compilerMain.map(\.relative) == ["compiler/src/main.tin"])

        // Non-matching query returns empty.
        #expect(FileFinder.match("zzz", in: files).isEmpty)
    }

    @Test func emptyQueryShowsOpenFilesFirst() {
        let files = [
            QuickOpenFile(path: "/r/a.tin", relative: "a.tin"),
            QuickOpenFile(path: "/r/b.tin", relative: "b.tin"),
            QuickOpenFile(path: "/r/c.tin", relative: "c.tin"),
        ]
        let matched = FileFinder.match("", in: files, openPaths: ["/r/c.tin", "/r/b.tin"])
        #expect(matched.map(\.relative) == ["c.tin", "b.tin", "a.tin"])
    }

    @Test func matchesFiftyThousandFilesQuickly() {
        var files: [QuickOpenFile] = []
        files.reserveCapacity(50_000)
        for i in 0..<50_000 {
            let rel = "pkg\(i / 500)/mod\((i / 25) % 20)/File\(i).tin"
            files.append(QuickOpenFile(path: "/r/" + rel, relative: rel))
        }
        let clock = ContinuousClock()
        let elapsed = clock.measure {
            let found = FileFinder.match("File42", in: files, limit: 100)
            #expect(!found.isEmpty)
            #expect(found.first?.name == "File42.tin")
        }
        // Generous ceiling for debug builds; release builds run in a few milliseconds.
        #expect(elapsed < .milliseconds(500), "Took \(elapsed)")
    }
}
