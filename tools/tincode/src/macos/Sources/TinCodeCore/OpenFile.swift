import EditorModels
import Foundation

/// A file in a tab, with the text that the reader edits.
@MainActor @Observable public final class OpenFile: Identifiable {
    /// How the file on disk relates to the text here.
    public enum Status: Equatable {
        case normal
        /// Another program changed the file, and the reader has unsaved edits. Saving waits for a decision.
        case conflict
        /// The file was deleted or moved.
        case missing
    }

    public private(set) var path: String
    public let buffer: TextBuffer
    public private(set) var status = Status.normal
    public private(set) var isEdited = false
    /// Why the last save or reload failed.
    public private(set) var failure: String?
    /// Whether the page has stopped answering, so that it can have edits that aren't in `buffer`.
    public internal(set) var mayMissEdits = false
    /// Why the text can't be edited, or nil.
    public private(set) var readOnly: String?

    @ObservationIgnored var editor: (any TextEditing)?
    /// Runs after each save.
    @ObservationIgnored var onSave: (() -> Void)?
    @ObservationIgnored private let settings: Settings
    @ObservationIgnored private var format: TextFile.Format
    /// The content of the file when it was last read or saved.
    @ObservationIgnored private var known: TextFile.Version
    /// The version of the buffer with that content.
    @ObservationIgnored private var savedVersion = 0
    @ObservationIgnored private var isChecking = false
    @ObservationIgnored private var needsCheck = false
    @ObservationIgnored var autoSaveSuspended = false
    @ObservationIgnored private var autosave: Task<Void, Never>?

    public nonisolated let id = UUID()
    public var name: String { Paths.name(path) }
    /// Whether something here isn't on disk.
    public var hasUnsavedText: Bool { readOnly == nil && (isEdited || status != .normal) }

    /// Whether closing has to ask.
    var losesText: Bool { hasUnsavedText || mayMissEdits && readOnly == nil }

    /// `path` is canonical.
    init(path: String, language: String = "plaintext", place: TextBuffer.Place = .init(), settings: Settings) throws {
        let file = try TextFile(path: path)
        self.path = path
        self.settings = settings
        format = file.format
        known = file.version
        readOnly = file.readOnly
        buffer = TextBuffer(text: file.text, language: language, place: place)
    }

    /// After an edit in the page.
    func textChanged() {
        isEdited = buffer.version != savedVersion
        guard isEdited else { return }
        autosave?.cancel()
        autosave = Task { [weak self, settings] in
            try? await Task.sleep(for: settings.saveDelay)
            if !Task.isCancelled { self?.saveAutomatically() }
        }
    }

    /// Never asks, and leaves conflicts and deleted files alone. A failure shows in `failure`.
    public func saveAutomatically() {
        if !autoSaveSuspended, settings.autoSaves, isEdited, status == .normal { try? save(creates: false) }
    }

    /// Fails during a conflict. Creates a deleted file again, unless `creates` is false.
    public func save(creates: Bool = true) throws {
        guard hasUnsavedText else { return }
        autosave?.cancel()
        try showingFailure {
            // The notice about a change on disk can arrive late.
            let disk = try TextFile.version(of: path, known: known)
            if let disk {
                if disk.hash != known.hash { status = .conflict }
                if status == .conflict { throw changed }
            } else if !creates {
                status = .missing
                return
            }
            try write { TextFile.Stamp(self.path) == disk?.stamp }
        }
    }

    /// Ends a conflict with the text here.
    public func keepMine() throws {
        guard readOnly == nil else { return }
        try showingFailure { try write() }
    }

    private func showingFailure(_ action: () throws -> Void) throws {
        do { try action() } catch {
            failure = error.localizedDescription
            throw error
        }
    }

    private var changed: Problem { Problem("Another program changed \(name).") }

    private func write(if isCurrent: () -> Bool = { true }) throws {
        guard let version = try TextFile.write(buffer.text, format, to: path, if: isCurrent) else {
            status = .conflict
            throw changed
        }
        known = version
        savedVersion = buffer.version
        isEdited = false
        status = .normal
        failure = nil
        onSave?()
    }

    /// Ends a conflict with the text on disk.
    public func reload() async {
        await editor?.flush()
        await load { try TextFile.read(path) }
    }

    /// Compares the text with the file, after a notice that it may have changed.
    func checkDisk() async {
        // Two checks at once would both replace the text, and the second one would look like a conflict.
        needsCheck = true
        guard !isChecking else { return }
        isChecking = true
        while needsCheck {
            needsCheck = false
            await compareWithDisk()
        }
        isChecking = false
    }

    /// Whether the file on disk still has the content that the text here comes from.
    var matchesDisk: Bool {
        status == .normal && (try? TextFile.version(of: path, known: known))?.hash == known.hash
    }

    private func compareWithDisk() async {
        do {
            guard let stamp = try TextFile.stamp(of: path) else {
                if status != .missing { status = .missing }
                return
            }
            let disk = stamp == known.stamp ? nil : try TextFile.read(path)
            if disk == nil || disk?.version.hash == known.hash {
                known = disk?.version ?? known
                if status != .normal { status = .normal }
                if isEdited { textChanged() }
            } else if isEdited {
                status = .conflict
            } else if let disk {
                await load { disk }
            }
        } catch { failure = error.localizedDescription }
    }

    private func load(_ contents: () throws -> TextFile.Contents) async {
        do {
            let file = try TextFile(contents())
            let version = buffer.version
            if buffer.text.utf8.elementsEqual(file.text.utf8) {
                savedVersion = version
            } else if await replace(with: file.text) {
                // The reader can have typed since then.
                savedVersion = version + 1
            } else {
                status = .conflict
                return
            }
            readOnly = file.readOnly
            format = file.format
            known = file.version
            status = .normal
            failure = nil
            isEdited = buffer.version != savedVersion
            if !isEdited { autosave?.cancel() }
        } catch {
            // The new content can't be shown, so the old text stays until the reader decides.
            status = .conflict
            failure = error.localizedDescription
        }
    }

    private func replace(with text: String) async -> Bool {
        if let editor { return await editor.replace(buffer, with: text) }
        buffer.replace(with: text)
        return true
    }

    func moved(to path: String, language: String) {
        self.path = path
        setLanguage(language)
    }

    func setLanguage(_ language: String) {
        guard language != buffer.language else { return }
        if let editor { editor.setLanguage(language, of: buffer) } else { buffer.setLanguage(language) }
    }

    /// The tab is gone.
    func close() { autosave?.cancel() }
}
