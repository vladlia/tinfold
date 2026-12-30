# TinCode Git Support Specification

**Status:** Agreed (rev 4).
**Target:** `TinCodeCore`, `EditorModels`, `TinCodeKit` (+ `kit/web`), and `TinCodeApp`.
**Related:** [TinCode PRD](PRD.md) · [UI & Navigation Spec](UI-NAVIGATION-SPEC.md) · [Design Decisions](../../../docs/DECISIONS.md#13-what-every-solution-optimizes-for)

## 1. Goals and Scope

Add standard, fast, minimalist Git support to TinCode across single-repo and multi-repo workspaces while keeping `TinCodeKit` opt-in so TinStudy remains completely unchanged.

### In Scope
- **Multi-repo workspace discovery:** Discover every local Git repository (`.git` directory or `gitdir` file for worktrees and submodules) at or below each workspace root, plus an enclosing ancestor repository when a workspace root is inside one.
- **Toolbar Repo & Branch Switcher (`⌃⌘B`):** Show `repo · branch` (or `relativePath · repo · branch` when multiple repos exist or a repo is nested) in `TopBar`, with a keyboard-searchable popover to inspect repos, check out local or remote tracking branches, and create new branches.
- **File tree status (`FilesPane`):** Color-coded filenames and right-aligned status badges (`M`, `A`, `U`, `D`, `R`, `C`, `T`, `!`), ancestor folder change dots, dimmed gitignored files (driven by `FileTree.Row.isIgnored`), and subtle branch pills on repo root folders.
- **Git sidebar (`⌘5`):** Switchable left sidebar (`Files ⌘1` / `Git ⌘5`) with per-repo sections (`relativePath · repo · branch`), Conflicts / Staged / Changes / Untracked lists, safe file staging/unstaging/discarding, Commit box, and lazy-loaded Commit History with expandable changed files.
- **Live editor gutter & inline hunk diff (`⇧⌘D`):** Opt-in CodeMirror 6 gutter showing live added/modified/deleted line markers against the Git index, with an inline hunk diff widget on clicking the git gutter or line number (Prev/Next Change, Stage Hunk, Revert Hunk, Full Diff) and Vim `]c` / `[c` navigation.
- **Unified diff views:** Three explicit comparison modes — editable Working diff (`Index → Live Buffer`), read-only Staged diff (`HEAD → Index`), and read-only Historical diff (`Parent → Commit`) — powered by `@codemirror/merge` with TinCode-owned controls.

### Out of Scope (this pass)
- Remote network operations: Fetch, Pull, Push, ahead/behind polling, and GitHub API integration (PRs, issues, CI checks).
- History-rewriting operations: interactive rebase, cherry-pick, reset, amend, stash management, and 3-way merge conflict editors.
- TinStudy changes: all new `TinCodeKit` / `kit/web` Git extensions are opt-in and disabled by default.

### Separate Navigation Enhancement (Independent Track)
These two navigation improvements were requested alongside this work and are tracked separately from Git core with their own acceptance tests:
1. **`FilesPane` three-dot (`ellipsis`) menu & bidirectional selection sync:**
   - **Always Select Opened File** (`Settings.alwaysSelectOpenedFile`, default `true`): switching tabs reveals (expands ancestors), selects, and scrolls to the file in `FilesPane`.
   - **Open File on Tree Selection** (`Settings.openOnTreeSelect`, default `true`): changing selection in `FilesPane` opens/switches to that file as a preview tab; when disabled, moving selection highlights without opening until double-click or explicit activation. (`↩` in `FilesPane` stays **Rename** per [PRD §7](PRD.md#7-shortcuts).)
   - Guard against feedback loops (programmatic `treeSelection` updates from tab switches do not re-trigger `showPreview`).
2. **Disabled app shortcut leakage (`WorkspaceWindow`):**
   - Consume matched `!command.isForTree` `AppCommand` shortcuts (all commands except `AppCommand.isForTree`: `.rename` and `.trash`) in `ShortcutWindow.performKeyEquivalent` even when currently disabled (e.g. `⌘]` at the end of navigation history or `⌘[` at the start) so they never fall through to CodeMirror's `Mod-]` (`indentMore`) / `Mod-[` (`indentLess`).

---

## 2. Repository Ownership, Identity & Discovery (`TinCodeCore`)

### 2.1 Separate Identities (Never Conflate Filesystem and Git Paths)
`Paths.canonical` resolves symlinks and returns `nil` for nonexistent paths, which breaks deleted files, broken symlinks, symlinks sharing targets, external symlink targets, and case-only renames. Maintain three distinct identities:

| Identity | Representation | Purpose |
| --- | --- | --- |
| **Repository identity** | Canonical working-tree root (`String`) | Deduplicates repos across workspace roots and windows |
| **Git entry identity** | `(repositoryID: String, repoPath: String)` where `repoPath` is the exact repo-relative POSIX path from Git | Keys `files`, staging, unstaging, discarding, diffing, history |
| **Editor identity** | Canonical file path (for `OpenFile`) or immutable `UUID` (for `GitSnapshot`) | Tab lookup, buffer storage, LSP, saving |

### 2.2 Ownership Rules
| Situation | Required Behavior |
| --- | --- |
| Multiple workspace roots inside one ancestor repo | One deduplicated `GitRepo` with `workspaceRoots: [String]`; display clearly notes when repo root extends outside opened workspace roots |
| Nested repository | Deepest containing repository owns any file beneath it |
| Submodule | Parent owns the gitlink entry; child repository owns files inside the submodule |
| Linked worktrees | Distinct `GitRepo` instances (distinct working-tree `root` and `gitDir`) sharing `commonDir` |
| Multiple windows showing one repository | Mutations serialize through a shared app-level `GitCoordinator` keyed by `repositoryID`; status updates broadcast to all windows containing that repo |
| File outside every workspace root (e.g. jump-to-definition into library) | No Git integration unless already inside a discovered workspace repo |
| No selected file / virtual tab | Toolbar retains the last explicitly selected repository (or first discovered repo); switches automatically when selecting a file inside a repo |

### 2.3 Ancestor Repository Scope Visibility
When a discovered repository's `root` is an ancestor of a workspace root (e.g., user opened `/repo/frontend` inside `/repo`):
- Display an explicit badge in `GitPane` and the `TopBar` popover (e.g., `Repo root outside workspace`).
- Distinguish repository-wide actions (`Stage All in Repo`, `Commit`, `Switch Branch`) with clear labeling, and visually group changes outside the opened workspace roots under an "Outside Workspace" subsection in `GitPane` so users never stage or commit unseen files by surprise.

### 2.4 Discovery (`GitDiscovery`)
Runs as a nonisolated background task on immutable workspace root lists using **filesystem inspection only** (zero Git subprocesses before trust approval; never following directory symlinks recursively):
1. **Ancestor check (filesystem-only):** For each workspace root, walk upward toward `/` looking for a `.git` directory or `.git` file (`gitdir: <path>`) to detect an enclosing candidate repository root.
2. **Descendant scan (filesystem-only):** Walk each workspace root (skipping `node_modules`, `.build`, `build`, `target`, `.swiftpm`, `.venv`, `__pycache__`, `DerivedData`, `.Trash`, and never descending into `.git` or symlinked directories) to find nested `.git` directories or `gitdir:` files. Do not skip `.worktrees` so linked worktrees under `.worktrees/*` are discovered.
3. **Trust gate before Git validation:** Check each candidate canonical root against the repository trust store (§3.2). Only **after** a repository is trusted does TinCode invoke `git rev-parse --show-toplevel --git-dir --git-common-dir` to validate the repository and resolve relative `gitdir`/`commondir` paths. Untrusted candidates run zero Git commands.
4. **Cancellation & staleness:** Discovery carries a workspace generation token; results for removed roots are discarded before publication on `@MainActor`.

### 2.5 `GitRepo` & Status Model
`GitRepo` is an `@MainActor @Observable` model owned by `GitService` (on `Workspace`):

- `id` (canonical `root`), `root`, `gitDir`, `commonDir`, `workspaceRoots: [String]`, `relativePath`, `name`, `extendsOutsideWorkspace: Bool`.
- `head: GitHead` — `.branch(name: String)`, `.detached(shortSHA: String)`, or `.unborn(name: String)`.
- `operationState: GitOperationState` — `.none`, `.merging`, `.rebasing`, `.cherryPicking`, `.reverting` (detected from `MERGE_HEAD`, `rebase-merge`/`rebase-apply`, `CHERRY_PICK_HEAD`, `REVERT_HEAD` in `gitDir`).
- `files: [String: GitFileStatus]` keyed by exact `repoPath` (plus an index mapping canonical paths of existing working-tree files for `FilesPane` lookup).
- `dirtyFolders: Set<String>` of ancestor folder paths containing any non-ignored change.
- `conflicted`, `staged`, `unstaged`, `untracked`: sorted `[GitChangedFile]` lists.
- `worktreeBranches: [String: String]` mapping branch names checked out in other linked worktrees to their worktree path (from `git worktree list --porcelain`).
- `indexRevision: GitIndexRevision` (derived from `HEAD` OID + `index` stat/fingerprint, incremented on mutations).

```swift
public enum GitChangeKind: String, Sendable, Equatable {
    case modified = "M"
    case added = "A"
    case deleted = "D"
    case renamed = "R"
    case copied = "C"
    case typeChanged = "T"
    case untracked = "U"
    case conflicted = "!"
}

public struct GitFileStatus: Sendable, Equatable {
    public let repoPath: String
    public let staged: GitChangeKind?
    public let unstaged: GitChangeKind?
    public let originalRepoPath: String?   // for renames/copies
    public let isSubmodule: Bool
    public let submoduleSummary: String?   // dirty / new commits
    public let isIntentToAdd: Bool

    /// Priority badge for FilesPane: conflicted > unstaged > staged.
    public var badge: GitChangeKind? { ... }
}
```

---

## 3. Swift 6 Concurrency, Trust, Process Runner & Watching (`TinCodeCore`)

### 3.1 Concurrency & Isolation Model
| Component | Isolation | Notes |
| --- | --- | --- |
| `GitService`, `GitRepo` | `@MainActor @Observable` | Publishes snapshots only after verifying repo is still attached and generation matches |
| Discovery, porcelain/log parsing, `LineDiff` | `nonisolated` pure functions on `Sendable` values | Executed on cooperative background pool (`Task.detached` / `nonisolated` async), never inheriting `@MainActor` |
| `GitCoordinator` | `actor` (app-wide, owned by `Workspaces`) | Serializes mutations per `repositoryID` via an explicit **per-repository async FIFO queue** (because Swift actors are reentrant across `await` points); enforces global read concurrency limit (max 4 concurrent `git` processes); never cancels an in-flight mutation due to a refresh |
| `GitRunner` | `nonisolated` async `Process` helper | Drains stdout and stderr concurrently off the main thread with bounded buffers and cancellation support |

### 3.2 Security & Trust Policy
Git commands can invoke repository-configured programs (hooks, filters, diff/merge drivers, filesystem monitors), and Git's own security docs warn against running commands in untrusted `.git` directories even when owned by the current user:
- **Repository trust gate:** Before executing background Git commands (`status`, `log`, `diff`, `ls-files`, `show`, `for-each-ref`, `diff-tree`, `worktree list`) in a newly discovered repository, check TinCode's trust store (reusing `LanguageSupport`'s persisted per-root trust model).
  - Prompt once per canonical repository root (showing the repo path and whether it extends outside the workspace) before enabling Git integration for that repo.
  - **Denied-trust behavior:** Mark the repo as untrusted in `GitPane` (with a **Trust Repository…** button to re-prompt), run zero Git commands in it, and show no badges/diffs/history for it.
- **Trusted executable & version check:** Resolve `git` strictly from system/user `$PATH` (via login shell) or `/usr/bin/git` — never from workspace/repo-local paths. Require Git `>= 2.36` (so `core.fsmonitor=false` is boolean rather than a hook pathname, and `git switch`/`git restore` are available); if Git is missing or older than 2.36, disable Git integration cleanly and show a non-fatal banner explaining why.
- **Sanitized environment & subprocess timeouts:** Strip `GIT_DIR`, `GIT_WORK_TREE`, `GIT_INDEX_FILE`, `GIT_OBJECT_DIRECTORY`, `GIT_ALTERNATE_OBJECT_DIRECTORIES`, and `GIT_CONFIG_PARAMETERS`; set `GIT_TERMINAL_PROMPT=0`. Enforce bounded timeouts on background read commands (e.g., 15 s) and allow user cancellation on explicit mutations (`commit`, `switch`) in case a hook or signing tool hangs.
- **Read-only background commands (`status`, `show`, `log`, `for-each-ref`, `diff`, `diff-tree`, `ls-files`, `rev-parse`, `worktree list`):**
  - Always pass `GIT_OPTIONAL_LOCKS=0` and `-c core.fsmonitor=false -c core.hooksPath=/dev/null -c core.quotepath=false`.
  - Respect Git's `safe.directory` ownership check; if Git rejects an untrusted repo owner, surface a clear non-fatal state in `GitPane` rather than overriding ownership checks.
- **Explicit user mutations (`commit`, `switch`, `add`, `restore`, `rm`, `apply`):**
  - Do **not** disable the user's normal Git hooks on explicit `git commit` (surface hook stderr clearly if a hook rejects the commit).
  - Always pass `--literal-pathspecs` before `-C <root>` (and `--` before paths) on every single-file operation so glob/pathspec metacharacters (`*`, `?`, `[...]`, `:(...)`) in filenames are treated literally.
- **Untrusted display strings:** Render branch names, file paths, commit subjects, authors, and stderr strictly as plain text (never interpreted as HTML/Markdown).

### 3.3 Status & Watching
- **Status command:**
  ```text
  git --literal-pathspecs -c core.fsmonitor=false -c core.hooksPath=/dev/null -c core.quotepath=false \
      -C <root> status --porcelain=v2 -z --branch --untracked-files=all
  ```
  `--untracked-files=all` enumerates individual untracked files in ordinary directories, though Git can still emit a directory entry (e.g., `? child/` for an untracked nested repository). Always verify entry type on disk (`isDirectory`) independently and **never** offer file-level Discard on any directory entry. Ignored-file dimming in `FilesPane` already uses `FileTree.Row.isIgnored` (`Ignore.swift`), so `git status` intentionally omits `--ignored`.
- **FSEvents integration:**
  - Hook into `Workspace.diskChanged` **before** `FileTree.visible` filters events, so changes inside `.git` and ignored/untracked directories reach `GitService`.
  - For ancestor repositories whose `root` extends outside workspace roots, changes outside workspace roots are refreshed on window focus, `.git` metadata events, and explicit Refresh (not by adding extra recursive FSEvents watches over arbitrary parent trees outside the workspace).
  - Handle `nil` (dropped FSEvents batch) by running full repository rediscovery and status reconciliation.
  - Watch each trusted repo's `gitDir` and deduplicated `commonDir` (`HEAD`, `index`, `packed-refs`, `refs/`, `MERGE_HEAD`, `rebase-merge`, `rebase-apply`, `CHERRY_PICK_HEAD`, `REVERT_HEAD`), plus `.git` creation/removal/replacement events, with ~250 ms debounce; share one watch per `commonDir` so multiple linked worktrees do not spawn simultaneous redundant refreshes.
  - Also refresh on `NSApplication.didBecomeActiveNotification`.
  - Per-repo coalescing: at most 1 running + 1 pending refresh per repo, subject to the global 4-process read cap.

---

## 4. Document Model & Three Diff Comparisons

### 4.1 Explicit `EditorTab` Model (Preserving `OpenFile` Guarantees)
Keep `OpenFile` strictly for filesystem-backed files (including read-only disk files). Introduce an explicit tab discriminator in `TinCodeCore`:

```swift
public enum EditorTab: Identifiable {
    case file(OpenFile)
    case snapshot(GitSnapshot)
}

public struct GitSnapshot: Identifiable, Equatable, Sendable {
    public enum Kind: Equatable, Sendable {
        case staged(repositoryID: String, repoPath: String, originalRepoPath: String?, headOID: String?, indexBlobID: String?)
        case deletedWorking(repositoryID: String, repoPath: String, indexBlobID: String?)
        case commit(repositoryID: String, hash: String, shortHash: String, subject: String, repoPath: String, parentPath: String?)
    }
    public let id: UUID              // independent buffer UUID for CodeMirror
    public let kind: Kind
    public let title: String         // e.g. "foo.tin (Staged)", "foo.tin (Deleted)", or "a1b2c3d: foo.tin"
    public let language: String
    public let baseText: String
    public let modifiedText: String
    public let isBinaryOrTooLarge: Bool
}
```

| Behavior | `.file(OpenFile)` (Normal or Working Diff) | `.snapshot(GitSnapshot)` (Staged or Historical Diff) |
| --- | --- | --- |
| Uses existing `OpenFile` | Yes | No |
| Editable | When file is writable | Never (enforced via `EditorState.readOnly` + `changeFilter`) |
| Auto-save / `⌘S` | Existing behavior | Never |
| Disk reconciliation & conflict banner | Existing behavior | Never (staged snapshots refresh when `indexRevision` changes) |
| LSP document registration | Existing behavior | Never |
| Unsaved-close / Quit prompts | Existing behavior | Never |
| Restored on app restart | Existing file policy | Not restored initially |

### 4.2 Three Distinct Diff Semantics
| View | Original (Base) | Modified (Right) | Tab Type | Available Actions |
| --- | --- | --- | --- | --- |
| **Working changes (existing file)** | Index (`:<repoPath>`) | Live `TextBuffer` | `.file(OpenFile)` | Stage Hunk, Revert Hunk, Edit |
| **Working changes (deleted file)** | Index (`:<repoPath>`) | Empty | `.snapshot(.deletedWorking)` | Stage File, Restore File (read-only) |
| **Staged changes** | `HEAD` (`HEAD:<originalRepoPath ?? repoPath>`) | Index (`:<repoPath>`) | `.snapshot(.staged)` | Unstage File / Unstage Hunk (read-only) |
| **Historical changes** | First parent (`<hash>^1:<parentPath>`, or empty tree for root commits) | Commit (`<hash>:<repoPath>`) | `.snapshot(.commit)` | Read-only inspection |

- **Absent index entry vs error:** Check index presence explicitly (`git ls-files --stage -z -- <repoPath>` or status record). An absent index entry (untracked file or staged deletion recreated on disk) means an **empty** base blob — never silently fall back to `HEAD`. An unreadable/failed `git show` disables diffing for that file and surfaces a non-fatal state rather than showing a false diff.
- **Large / binary blobs:** Blobs containing NUL bytes or exceeding TinCode's text limit (10 MB) are never loaded into CodeMirror; snapshots show a bounded explanatory placeholder ("Binary file" / "File too large to diff").

### 4.3 Byte-Bounded Caching, Text Normalization & Live `LineDiff`
- **Byte-bounded LRU cache:** Cap cached base blobs by **total retained bytes** (e.g., **16 MiB** across the app, evicting LRU entries) and cap expanded commit-history file lists (e.g., max 20 expanded commits per repo).
- **Text representation & CRLF/EOF contract:**
  - `TextFile.swift` strips UTF-8 BOMs and normalizes consistent CRLF to LF for `TextBuffer.text` (preserving mixed line endings and marking unsupported encodings read-only).
  - Apply the same normalization when creating the display base text for live gutter diffing so CRLF files don't show every line as modified, while recording `(hasBOM, lineEnding, hasTrailingNewline)` metadata so **Revert Hunk** preserves exact trailing-newline semantics.
  - When a file has `.gitattributes` clean/smudge filters, mixed line endings, or unsupported encoding conversions that prevent byte-exact hunk round-tripping, disable **partial hunk staging** while keeping whole-file Stage/Unstage enabled.
- **Live `LineDiff` (in-memory Swift Myers diff):**
  - Used for live gutter markers, inline hunk preview, and in-buffer **Revert Hunk**.
  - Never copy `TextBuffer.text` synchronously on every keystroke based on line count alone: debounce (~60 ms) **before** copying `TextBuffer.text`, run `LineDiff` off the main thread with a byte cap (e.g. skip live diff > 2 MB or cap Myers edit-distance steps with a graceful fallback), and drop stale results if `TextBuffer.version` advanced.
  - Each computed diff carries a `GitDiffRevision`:
    ```swift
    public struct GitDiffRevision: Equatable, Sendable {
        public let repositoryID: String
        public let repoPath: String
        public let bufferID: UUID
        public let bufferVersion: Int
        public let indexBlobID: String?
        public let headID: String?
    }
    ```

---

## 5. Safe Git Mutations & Edge Cases

### 5.1 Partial Hunk Staging & Unstaging (Byte-Correct)
- **Authoritative patch source & exact correspondence:** Derive actionable patches from Git's own unified diff with context (`-U3`), and require an **exact correspondence** between the selected change and the Git patch hunk:
  - If Git's `-U3` output merges multiple independently displayed live changes into a single combined hunk (e.g., edits on lines 1 and 5 separated by 3 unchanged lines), TinCode **refuses** the ambiguous partial action with a clear notice explaining that adjacent edits share `-U3` context (offering whole-file Stage or Full Diff instead) — **never** silently staging additional unreviewed changes.
  - **File-mode isolation:** When `git diff -U3` includes `old mode` / `new mode` headers alongside text hunks, strip unrelated mode headers from the generated single-hunk patch (or refuse partial hunk staging/unstaging when mode changes are present) so staging/unstaging a text hunk never silently alters the index file mode.
  - Disable partial hunk staging for ordinary untracked files (where `git diff -U3 -- <untracked>` produces no patch); offer whole-file Stage instead.
  - **Stage Hunk** (working view):
    1. Validate `GitDiffRevision` matches active buffer & repo revision.
    2. Flush pending editor edits (`await editor.flush()`). Save the buffer **without** Format-on-Save (or if formatting ran, revalidate `GitDiffRevision` and abort with a brief notice if the hunk changed).
    3. Inside `GitCoordinator`'s per-repo queue, revalidate `indexBlobID` and `bufferVersion`, run `git --literal-pathspecs -C <root> diff -U3 -- <repoPath>`, verify exact hunk correspondence, revalidate `indexBlobID` immediately before apply, and pipe that single hunk patch to `git apply --cached`.
    4. Refresh repo status and invalidate cached blobs (even if apply fails).
  - **Unstage Hunk** (staged snapshot view):
    1. Validate `GitDiffRevision` (`headID`, `indexBlobID`).
    2. Inside `GitCoordinator`'s per-repo queue, run `git --literal-pathspecs -C <root> diff --cached -U3 -- <repoPath>`, verify exact hunk correspondence, revalidate `indexBlobID` immediately before apply, and pipe to `git apply --cached --reverse`.
    3. Refresh repo status and update the staged snapshot's `baseText`/`modifiedText`.
- **Revert Hunk (in editor):**
  - Validate `GitDiffRevision`, then dispatch a single normal undoable CodeMirror transaction replacing the hunk's line range with `oldLines` (preserving trailing-newline semantics). Modifies only the editor buffer (`⌘Z` immediately restores it; no confirmation dialog, no Git subprocess).

### 5.2 Whole-File Stage, Unstage, Discard & Commit
- **Operation-state permission matrix:**
  - When `repo.operationState != .none` (`.merging`, `.rebasing`, `.cherryPicking`, `.reverting`) or `!repo.conflicted.isEmpty`: disable **Commit** and **Switch Branch**, and display the active operation banner in `GitPane`. Whole-file Stage/Unstage remains available only for non-conflicted files (or resolving a conflict explicitly via Stage File).
- **Stage / Unstage file:**
  - **Stage File (existing file):** If an open buffer for that path is non-missing and has unsaved edits, flush and save it first (aborting if save fails/conflicts/is cancelled) so disk and index stay aligned; then run `git --literal-pathspecs -C <root> add -- <repoPath>`.
  - **Stage Deletion (working-tree deleted file):** Never call `OpenFile.save()` (which would recreate the deleted file on disk). Preserve any open `.missing` buffer untouched, skip saving, revalidate that the file is still absent on disk immediately before staging, and run `git --literal-pathspecs -C <root> add -- <repoPath>` (or `git rm --cached`).
  - **Unstage File:**
    - Ordinary / copied file: `git --literal-pathspecs -C <root> restore --staged -- <repoPath>` (or `git --literal-pathspecs -C <root> rm --cached -- <repoPath>` when `HEAD` is unborn).
    - **Staged rename:** Pass **both** `originalRepoPath` and `repoPath` (`git --literal-pathspecs -C <root> restore --staged -- <originalRepoPath> <repoPath>`) so unstaging a rename does not leave `originalRepoPath` staged for deletion. (Keep copy unstaging destination-only.)
- **Discard File (safe 7-step contract):**
  - Never offered on directories (verified via `isDirectory` on disk in addition to Git status).
  - Sequence:
    1. Flush pending editor messages (`await editor.flush()`).
    2. Check for unsaved edits on any open buffer for that path and include that warning in the confirmation dialog.
    3. Suspend auto-save for the affected `OpenFile`.
    4. Execute inside `GitCoordinator`'s per-repo queue — **revalidating buffer version, disk version, entry type, and Git entry status after the last `await`/suspension point** (extracting a validated Trash helper rather than calling `Workspace.trash()` directly, which would insert another `app.flush()` suspension point after validation):
       - Tracked unstaged changes: `git --literal-pathspecs -C <root> restore --worktree -- <repoPath>` (restores from index, preserving staged changes on partially staged files).
       - Untracked file: move to Trash via `FileManager.default.trashItem(at:resultingItemURL:)` and preserve open buffers per `Workspace.swift`.
    5. Reconcile open buffer through `OpenFile` (preserving any concurrent edits if something changed mid-flight).
    6. Resume auto-save and refresh Git status.
- **Commit (reviewed-index validation):**
  - Enabled only when `!repo.staged.isEmpty`, commit summary is non-empty, `repo.conflicted.isEmpty`, and `repo.operationState == .none`.
  - Compute a read-only `(headOID, indexFingerprint)` (using `HEAD` OID + SHA-256 / stat of `.git/index` — never calling `git write-tree`, which writes to `.git/objects`).
  - **Pin the reviewed `(headOID, indexFingerprint)` when commit composition begins** (and whenever the user explicitly reviews/acknowledges a refreshed staged list). If an external refresh or mutation changes `(headOID, indexFingerprint)` while the user is typing, mark the commit approval stale (requiring an explicit review/re-click before committing) and **revalidate `(headOID, indexFingerprint)` again inside `GitCoordinator`'s per-repo queue immediately before running `git -C <root> commit -F -`**. If either changed, abort the commit, refresh the staged list, preserve the commit message, and require another explicit Commit. (External processes mutating `.git/index` concurrently after `git commit` starts remain subject to Git's own `index.lock`.)
  - Honors normal user hooks (pre-commit / commit-msg); if a hook modifies staged content or rejects the commit, always reconcile repo status, index blobs, and commit history afterward. On failure, keep the commit message intact and show stderr.

### 5.3 Branch Listing & Checkout Safety
- **List branches:**
  `git -C <root> for-each-ref --format=%(refname)%00%(refname:short)%00%(objectname:short)%00%(HEAD)%00%(upstream:short) refs/heads refs/remotes`
  - Exclude symbolic `*/HEAD` refs.
  - Cross-reference `worktreeBranches`: if a branch is already checked out in another linked worktree, display the worktree path and disable switching to it.
- **Pre-checkout save contract:**
  1. Block switching if `repo.operationState != .none` or `!repo.conflicted.isEmpty` (with clear explanation).
  2. Flush pending editor edits (`await editor.flush()`). Abort if flush fails.
  3. Block checkout if any open buffer in that repo is in an unresolved `.missing` (deleted-on-disk) state — never silently recreate deleted files via `OpenFile.save()`.
  4. Save all dirty non-missing open buffers belonging to that repo (aborting if any save fails, conflicts, or is cancelled).
- **Execution (arguments passed directly via `Process`):**
  - Local branch: `git -C <root> switch -- <branch>`
  - Remote branch (e.g. `origin/feat`): if no local branch named `feat` exists, run `git -C <root> switch --track -- <remoteRef>`. If a local branch named `feat` already exists with an **unrelated upstream**, never silently switch to it — show an error explaining the name collision.
  - New branch: validate with `git check-ref-format --branch <name>`, then run `git -C <root> switch -c <name>` (note: `-c` consumes the next argument directly; do **not** insert `--` between `-c` and `<name>`).
  - **No silent auto-stashing.**
- **Post-checkout reconciliation (always runs, even on failure):**
  - Refresh repo status, invalidate base blob cache, and reconcile all open buffers in that repo against disk (`OpenFile` reloads clean buffers as one undoable change and flags deleted/conflicted files via `FileBanner`).

### 5.4 Commit History (Read-Only)
- **Pagination pinned to starting OID:**
  - Resolve `HEAD` OID on first page load (if unborn, show empty history with no error).
  - Fetch 51 commits pinned to that starting OID using **NUL-delimited fixed-field records** (`6` NUL-terminated fields per commit, since NUL cannot appear in Git commit metadata or subjects):
    ```text
    git -C <root> log <startOID> --skip=<n> -n 51 -z --format=%H%x00%h%x00%an%x00%at%x00%D%x00%s
    ```
    Parse strictly in 6-field chunks (avoiding `%x1e`, which can appear in a commit subject).
- **Changed files on commit expand:**
  ```text
  git -C <root> diff-tree --no-commit-id --name-status -M -r -z --root -m --first-parent <hash>
  ```
  - Merge commits compare against their first parent (`-m --first-parent`).
  - Root commits compare against the empty tree (`--root`).
  - Rename detection (`-M`) retains both `parentPath` and `repoPath`.

---

## 6. Editor Gutter, Inline Diff & Unified Diff (`TinCodeKit` + `kit/web`)

### 6.1 TinStudy Isolation Contract
Both TinCode and TinStudy share the rebuilt `editor.js` bundle (`kit/web/build.mjs`). All Git features are strictly opt-in:
- When `gitEnabled == false` (the default on `CodeEditorHost`, used by TinStudy and `SourceView`):
  - Zero Git CodeMirror extensions, gutters, DOM nodes, listeners, observers, or diff computations are installed.
  - Zero new Vim bindings (`]c`, `[c`) are registered; no global Vim mapping leakage.
- Audit `EditorHost.swift`'s `EditorVimCommand.allCases` so `nextGitChange`/`previousGitChange` route cleanly through `WindowModel.action(for:)` and respect capability/availability checks.
- Measure `editor.js` bundle size and initial load time before/after, and run the full TinStudy test suite (`swift test --package-path tools/tinstudy/app`) against the rebuilt bundle.

### 6.2 `EditorModels` & `CodeEditorHost` Additions
- `EditorModels`: `GitHunk`, `GitDiffRevision`, `EditorDiffView` (`.none` or `.unified(baseText: String, readOnly: Bool, revision: GitDiffRevision)`), and `EditorVimCommand.nextGitChange` / `.previousGitChange`.
- `CodeEditorHost` (all defaulting to disabled/no-op):
  - `var gitEnabled: Bool { get }` (default `false`)
  - `var gitHunks: [GitHunk] { get }` (default `[]`)
  - `var gitHunksRevision: Int { get }` (default `0`)
  - `var diffView: EditorDiffView { get }` (default `.none`)
  - `func stageGitHunk(id: String, revision: GitDiffRevision)`
  - `func unstageGitHunk(id: String, revision: GitDiffRevision)`
  - `func openFullDiff()`

### 6.3 CodeMirror 6 Runtime (`kit/web/git.js` + `@codemirror/merge`)
- **Preserve `EditorState` & undo history:**
  - `kit/web/index.js` keeps one `EditorState` per buffer UUID. Toggling Working Diff mode reconfigures a `Compartment` on that **existing** `EditorState` — never recreating the buffer or dropping undo/redo history.
  - Gutter markers, inline diff widgets, and updated base blobs apply via CodeMirror `StateEffect`s that do not touch undo history.
  - Tab switches and web-process restarts restore the active diff compartment and gutter state cleanly from Swift.
- **`gitGutter` & inline hunk widget:**
  - Slim 3px vertical bar beside line numbers using the existing `ink.css` tokens (`--tm-sorted` added, `--tm-compare` modified, `--tm-danger` deletion notch).
  - Clicking a git gutter bar, clicking the line number (`lineNumbers` gutter) on a changed line, or pressing `⇧⌘D` toggles a `Decoration.widget({ block: true, side: 1 })` showing original lines (escaped as plain text), hunk index, **Prev/Next Change**, **Stage Hunk**, **Revert Hunk** (single undoable CM transaction), **Full Diff**, and **Close (`Esc`)**.
  - Widget actions include `(hunkID, revision)` and are ignored by Swift if stale.
- **Unified diff (`@codemirror/merge`):**
  - Configure `unifiedMergeView({ original: baseText, mergeControls: false, highlightChanges: true, gutter: true })`.
  - **Disable CodeMirror's native `mergeControls`** (CodeMirror's built-in Accept edits the in-memory `original` doc without staging in Git). Render TinCode-owned **Stage / Unstage** controls (which execute real Git operations and refresh `original` via a `StateEffect` afterward) and **Revert** (which modifies only the live editor buffer as an undoable edit, with no Git subprocess).
  - Swift's `[GitHunk]` is the single source of truth for hunk navigation (`nextGitChange` / `previousGitChange`) across gutter, inline widget, and diff header.

---

## 7. TinCode macOS UI & Shortcuts (`TinCodeApp`)

### 7.1 Toolbar (`TopBar`)
- **Repo / Branch switcher pill (`⌃⌘B`):** Hidden when 0 repos are discovered. Shows `repo · branch` (or `relativePath · repo · branch` when multiple repos exist or nested) alongside `Keycap(keys: AppCommand.switchBranch.keys)` (respecting `Show Hot Keys`).
- Opens a keyboard-searchable SwiftUI popover listing all discovered repos (`relativePath · repo · branch`, with external-root indicator when applicable), local branches (with worktree-occupied indicator), remote branches, and a **New Branch…** inline input.

### 7.2 Switchable Left Sidebar (`Files ⌘1` / `Git ⌘5`)
- Compact 36pt header with `Files ⌘1` and `Git ⌘5` segmented toggle (with total changed-files badge and `Keycap`s) and contextual right-side controls (Quick Open, New File, and the three-dot menu in `Files`; Refresh in `Git`).

### 7.3 `FilesPane` & `GitPane`
- **`FilesPane`:** Repo root rows show a subtle branch pill; file rows show `Ink`-colored filenames (`amber` M, `mint` A/U, `coral` D/!, `sky` R/C/T) + right-aligned single-letter badge (`M`/`A`/`U`/`D`/`R`/`C`/`T`/`!`); ancestor folders show a subtle dot when in `repo.dirtyFolders`; ignored files dim via `FileTree.Row.isIgnored` when `Show Ignored Files` is on.
- **`GitPane`:** Collapsible per-repo sections (`relativePath · repo · branch` + inline branch menu + operation-state banner when merging/rebasing):
  - **Commit box:** Summary + optional body; **Commit** button (`⌘↩` scoped strictly to the focused commit text field, disabled when nothing is staged or conflicts exist).
  - **Conflicts (`N`)** (shown when non-empty): opens the working file directly.
  - **Staged (`N`):** Unstage button; click opens read-only Staged snapshot diff (`HEAD → Index`).
  - **Changes (`N`) & Untracked (`N`):** Stage All button; per-file Stage and Discard buttons; click opens editable Working diff (`Index → Live Buffer`).
  - **History:** Lazy-loaded 50 commits/page + **Load more**; click expands changed files; click file opens read-only Commit snapshot diff.

### 7.4 Shortcuts (`AppCommand`)

| Command | Shortcut | Vim Normal | Scope / Notes |
| --- | --- | --- | --- |
| `git` ("Git") | `⌘5` | — | View menu / Sidebar |
| `switchBranch` ("Switch Branch") | `⌃⌘B` | — | Go / Git menu / TopBar |
| `nextGitChange` ("Next Change") | `⌥⌘↓` | `]c` | Go / Git menu (verified in `WKWebView`) |
| `previousGitChange` ("Previous Change") | `⌥⌘↑` | `[c` | Go / Git menu (verified in `WKWebView`) |
| `toggleInlineDiff` ("Toggle Inline Diff") | `⇧⌘D` | — | Editor / Git menu (avoids macOS Dock `⌥⌘D`) |

All five commands are registered in `AppCommand`, included in `MainMenu`, `CommandPalette`, and `TinCodeShortcuts` (`ShortcutGuideView`), with `Keycap`s on all visible controls (respecting `Show Hot Keys`), and Vim `]c` / `[c` documented in TinCode's extra `VimCheatSheet` section (verified for zero collisions via `everyShortcutReachesOneMenuItem`).

Commit (`⌘↩`) is intercepted before `ShortcutWindow`'s global `AppCommand.runCurrent = "⌘↩"` dispatch whenever the commit text field has focus — including when Commit is disabled (preventing `⌘↩` from accidentally running a program while typing a commit message).

---

## 8. Performance & Memory Verification

Following [Design Decisions §13](../../../docs/DECISIONS.md#13-what-every-solution-optimizes-for) and [PRD §9](PRD.md#9-performance):
- Measure before and after (Git disabled vs enabled on the 10,000-line test file): key-press p95 latency (stay < 16 ms), tab switch latency (< 50 ms), launch time (< 1 s), discovery/refresh time, peak memory, and `editor.js` bundle size + load time.
- Verify memory bounds: 16 MiB blob LRU cap, 50-commit pagination + 20-commit expanded file cache cap, 2 MB live-diff byte cap.

---

## 9. Implementation Milestones & Regression Matrix

| Milestone | Deliverable |
| --- | --- |
| **A** | Repository identity, `GitDiscovery`, trust policy, `GitRunner`, `GitCoordinator`, porcelain v2 parser, and FSEvents watching (`TinCodeCore`) |
| **B** | Read-only `TopBar` repo/branch indicator, `FilesPane` status badges/dots/branch pills, and read-only `GitPane` |
| **C** | `EditorTab` (`.file` / `.snapshot`), staged & historical snapshots, `@codemirror/merge` unified diff with `mergeControls: false`, and history pagination |
| **D** | Safe whole-file Stage, Unstage, Discard (7-step contract + Trash), Commit, and Branch Switching |
| **E** | Live `LineDiff`, opt-in `gitGutter`, inline hunk diff widget, undoable Revert Hunk, `]c`/`[c` & `⌥⌘↑/↓` navigation, and TinStudy isolation verification |
| **F** | Revision-validated partial hunk Staging & Unstaging (via `git diff -U3` + `git apply --cached`) with byte-exact index verification |

### Mandatory Regression Tests
- Partially staged files with overlapping staged and unstaged edits; Discard preserves staged content.
- Staging the 2nd/3rd hunk after an earlier insertion (verified against exact `git show :<path>` bytes and index file mode), file-mode change isolation during partial hunk staging/unstaging, combined `-U3` hunk ambiguity refusal, and disabled partial staging on untracked files.
- Staged rename unstaging restores both `originalRepoPath` and `repoPath` (copy unstaging stays destination-only); staged rename diff compares against `HEAD:<originalRepoPath>`.
- External index mutation during commit composition or before `git apply --cached` (invalidates/aborts and refreshes without committing unreviewed changes); checkout blocked on unresolved `.missing` buffers.
- Format-on-Save during staging and concurrent editing during checkout / Discard.
- Independent navigation track: `FilesPane` three-dot menu toggles (`alwaysSelectOpenedFile` expand/scroll/select + `openOnTreeSelect` preview vs highlight-only without feedback loops) and disabled `⌘]`/`⌘[` never leaking to CodeMirror indent.
- Untracked directories containing ignored files (ensuring `--untracked-files=all` never trashes ignored files).
- Two workspace roots inside one ancestor repo; nested repos; submodules; two linked worktrees sharing `commonDir`/refs.
- Broken symlinks, external symlink targets, deleted files, and pathspec metacharacters (`*`, `[a]`) in filenames.
- Dropped FSEvents batches (`nil`) and root removal during pending discovery/refresh.
- CRLF, mixed line endings, UTF-8 BOM, missing final newline, and Unicode filenames.
- Diff/Edit toggling preserving `EditorState` undo/redo and tab switching; `.snapshot` tabs during Save All, Quit, restore, and web-process restart.
- Commit field `⌘↩` when Commit is disabled vs `AppCommand.runCurrent`; `⌥⌘↑/↓` and `⇧⌘D` in real `WKWebView`.
- Full TinStudy test suite (`swift test --package-path tools/tinstudy/app`) with rebuilt `editor.js` verifying zero Git extensions/DOM/Vim leakage.
