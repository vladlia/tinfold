import EditorModels
import Foundation

/// Changes to any number of files, which the reader sees before they happen.
public struct EditPlan: Sendable {
    fileprivate enum Target: Sendable {
        /// The text of a tab, in the version that the edits are for.
        case tab(OpenFile, version: Int)
        case disk(TextFile)
    }

    fileprivate struct Change: Sendable {
        let path: String
        let edits: [EditorEdit]
        let target: Target
    }

    fileprivate let changes: [Change]
    /// The places of the edits, with the present text.
    public let files: [FileMatches]

    /// A file has changed since the server made the edits, so ask it again. Nothing has changed yet.
    public struct Stale: Error { public init() {} }

    /// The name to change isn't at its place any more, so another one could be there.
    public struct Moved: LocalizedError {
        public let errorDescription: String? = "The name has moved. Put the cursor on it and rename it again."
    }

    /// Some files have changed, and others haven't.
    public struct Failure: LocalizedError {
        let reason: String
        public let changed, unchanged: [String]

        public var errorDescription: String? {
            func names(_ paths: [String]) -> String { paths.map { "\n" + $0 }.joined() }
            return reason + (changed.isEmpty ? "\n\nNothing has changed." : "\n\nChanged:\(names(changed))")
                + (changed.isEmpty ? "" : "\n\nNot changed:\(names(unchanged))")
        }
    }
}

extension Workspace {
    /// Asks for new edits until no tab changes meanwhile, and prepares them.
    private func plan(_ ask: () async throws -> WorkspaceEdit) async throws -> EditPlan {
        while true {
            await flush()
            // A server can know a text on disk before its tab does.
            for tab in app.open.flatMap(\.tabs) { await tab.checkDisk() }
            let versions = Dictionary(uniqueKeysWithValues: tabs.map { ($0.id, $0.buffer.version) })
            do { return try await prepare(ask(), versions) } catch is EditPlan.Stale { try Task.checkCancellation() }
        }
    }

    /// What a new name for the symbol `old` at a position changes.
    public func renaming(
        _ old: String, in file: OpenFile, at position: EditorPosition, to name: String
    ) async throws -> EditPlan {
        try await plan {
            guard file.buffer.word(at: position) == old else { throw EditPlan.Moved() }
            guard let server = languages.server(of: file) else { throw Problem("The language server has ended.") }
            return try await server.rename(in: file, at: position, to: name)
        }
    }

    /// What a code action changes. If the text changes meanwhile, the action is out of date too.
    public func effect(of action: CodeAction, in file: OpenFile) async throws -> EditPlan {
        guard let server = languages.server(of: file) else { throw Problem("The language server has ended.") }
        let versions = Dictionary(uniqueKeysWithValues: tabs.map { ($0.id, $0.buffer.version) })
        return try await prepare(server.edit(of: action), versions)
    }

    /// `versions` has those that the server knew when it made the edits.
    private func prepare(_ edit: WorkspaceEdit, _ versions: [UUID: Int]) async throws -> EditPlan {
        var tabs: [EditPlan.Change] = [], texts: [String: String] = [:]
        for (path, edits) in edit.files {
            guard let (owner, file) = app.find(path) else { continue }
            if owner !== self, file.hasUnsavedText {
                throw Problem("\(file.name) has unsaved text in another window. Save it there first.")
            }
            if let reason = file.readOnly { throw Problem("\(file.name) can't change. \(reason)") }
            if file.status != .normal {
                throw Problem("Another program changed or removed \(file.name). Decide which text to keep first.")
            }
            if owner === self, versions[file.id] != file.buffer.version { throw EditPlan.Stale() }
            // Another window counts its versions by itself.
            if owner === self, let version = edit.versions[path], version != file.buffer.version {
                throw Problem("The language server's edits are for an older text of \(file.name). Try again.")
            }
            texts[path] = file.buffer.text
            tabs.append(.init(path: path, edits: edits, target: .tab(file, version: file.buffer.version)))
        }
        let open = tabs
        return try await Task.detached { [texts] in
            var changes = open, files: [FileMatches] = []
            for (path, edits) in edit.files where texts[path] == nil {
                let file = try TextFile(path: path)
                if let reason = file.readOnly { throw Problem("\(Paths.name(path)) can't change. \(reason)") }
                changes.append(.init(path: path, edits: edits, target: .disk(file)))
            }
            changes.sort { $0.path < $1.path }
            for change in changes {
                let text = if case .disk(let file) = change.target { file.text } else { texts[change.path] ?? "" }
                guard EditorEdit.apply(change.edits, to: text) != nil else {
                    throw Problem("The edits of the language server don't fit \(Paths.name(change.path)).")
                }
                files.append(FileMatches(path: change.path, text: text, ranges: change.edits.map(\.range)))
            }
            return EditPlan(changes: changes, files: files)
        }.value
    }

    /// Makes the changes. Fails with `Stale` before the first one if any file isn't as it was, and with `Failure`
    /// if a later one goes wrong.
    public func apply(_ plan: EditPlan) async throws {
        guard await app.flush() else { throw Problem("The editor doesn't answer, so the last edits may be missing.") }
        let closed = plan.changes.filter { if case .disk = $0.target { true } else { false } }
        guard tabsAreCurrent(plan), await Task.detached(operation: { closed.allSatisfy(\.isCurrentOnDisk) }).value,
            // The reader can have opened or edited a file during the check.
            tabsAreCurrent(plan)
        else { throw EditPlan.Stale() }

        // A disk can refuse a change more easily than an editor, so it comes first.
        var (changed, reason) = await Task.detached { Self.write(closed) }.value
        for change in plan.changes where reason == nil {
            guard case .tab(let file, _) = change.target else { continue }
            // The other changes took time, in which another window can have closed, moved or changed the file.
            if isCurrent(change), await apply(change.edits, to: file), app.find(change.path)?.1 === file {
                changed.append(change.path)
            } else {
                reason = "\(file.name) has changed meanwhile."
            }
        }
        if let reason {
            let unchanged = plan.changes.map(\.path).filter { !changed.contains($0) }
            throw EditPlan.Failure(reason: reason, changed: changed, unchanged: unchanged)
        }
    }

    /// Whether the tabs still have the same text, and the same files have one.
    private func tabsAreCurrent(_ plan: EditPlan) -> Bool {
        plan.changes.allSatisfy(isCurrent)
    }

    private func isCurrent(_ change: EditPlan.Change) -> Bool {
        let open = app.find(change.path)?.1
        guard case .tab(let file, let version) = change.target else { return open == nil }
        return open === file && file.buffer.version == version && file.readOnly == nil && file.matchesDisk
    }

    private func apply(_ edits: [EditorEdit], to file: OpenFile) async -> Bool {
        guard await file.editor?.apply(edits, to: file.buffer) ?? file.buffer.apply(edits) else { return false }
        // The page reports only an edit that it made itself.
        app.find(file.path)?.0.edited(file.buffer, reloaded: false)
        return true
    }

    /// Writes one file after the other until one fails. Returns the paths of those with the new text.
    private nonisolated static func write(_ changes: [EditPlan.Change]) -> (changed: [String], failure: String?) {
        var changed: [String] = []
        for change in changes {
            guard case .disk(let file) = change.target, let text = EditorEdit.apply(change.edits, to: file.text) else {
                continue
            }
            do {
                let stamp = try TextFile.version(of: change.path, known: file.version)
                guard stamp?.hash == file.version.hash,
                    try TextFile.write(text, file.format, to: change.path, if: { TextFile.Stamp(change.path) == stamp?.stamp })
                        != nil
                else { return (changed, "\(Paths.name(change.path)) has changed on disk meanwhile.") }
                changed.append(change.path)
            } catch { return (changed, error.localizedDescription) }
        }
        return (changed, nil)
    }
}

extension EditPlan.Change {
    /// Whether the file on disk still has the text that the edits are for.
    fileprivate var isCurrentOnDisk: Bool {
        guard case .disk(let file) = target else { return true }
        return (try? TextFile.version(of: path, known: file.version))?.hash == file.version.hash
    }
}
