# TinCode UI, Vim Navigation, Shared Kit, Run, and Workspace Detection Spec

**Design mockup:** [workspace.png](design/workspace.png)

## 1. Goals

- Borrow TinStudy's minimalist, keyboard-first UI elements into TinCode by sharing them cleanly in `TinCodeKit`.
- Keep the chrome **ultra-minimalist**: a clean `Files` sidebar (no noisy components pill block), a calm top bar (no crowded row of code-action icons), and a status bar that hides error/warning icons when counts are zero.
- Provide **one shortcut (`⇧⌘/`)** and toolbar button to open the shared TinStudy **Shortcut Guide** (with search `⌘F`, `Vim` mode toggle `⌘K`, and `PgUp`/`PgDn` scrolling), while keeping `Keycap`s next to all visible actionable buttons (respecting `Show Hot Keys`).
- Make Vim mode a first-class navigation and coding experience while keeping TinStudy's Vim behavior untouched.
- Default the editor monospace font to **Fira Code** with a crisp coding-font fallback stack.
- Generically detect workspace projects and toolchains (Tinfold, Swift, Go, Rust, Node, Python) for nearest-manifest LSP rooting and **running programs (`⌘R`)**, prompting with a **Run Configuration** sheet/picker when no `main.tin` (or unambiguous entry point) exists.

## 2. Shared `TinCodeKit` Components & Swift 6 Isolation

Move these three components out of `tools/tinstudy/app/Sources/TinStudyApp/` into `tools/tincode/kit/swift/Sources/TinCodeKit/`, refactoring TinStudy to consume them with zero behavior change.

| Type | Isolation / Concurrency | Ownership |
| --- | --- | --- |
| `ShortcutGuideView` | `@MainActor` SwiftUI `View`; takes immutable `Sendable` `[ShortcutSection]` | Presented sheet |
| `KeystrokeDisplay` | `@MainActor @Observable` | Window-owned; stopped on window close |
| `Keystroke`, `KeystrokeLog` | Plain `Sendable` value types | Owned by `KeystrokeDisplay` |
| `FocusScopeOverlayView` | `@MainActor` `NSView` | Window-owned |
| `DoubleShiftTracker` | Plain `Sendable` value type (no AppKit refs) | Window-owned |

### 2.1 `ShortcutGuideView`
- Reuses `TinCodeKit`'s existing `ShortcutSection`, `ShortcutEntry`, `ShortcutCard`, `ShortcutQuery`, and `VimCheatSheet`.
- Parameters: `leftSections: [ShortcutSection]`, `rightSections: [ShortcutSection]`, `extraVimSections: (left: [ShortcutSection], right: [ShortcutSection]) = ([], [])`, `shortcutsFooter: String`, `vimFooter: String`.
- Preserves search (`⌘F`), two-column cards, `Shortcuts` / `Vim` mode toggle (`⌘K`), `PgUp`/`PgDn` paging while search field is focused (extracting primitive `windowNumber`/`down` before `@MainActor`), empty state, and `Esc` (clears query first, then dismisses).
- Wired in TinCode as `AppCommand.shortcutGuide = "⇧⌘/"` (`View` menu + single toolbar button).

### 2.2 `KeystrokeDisplay` / `KeystrokeRow`
- Parameterized by:
  - `window: NSWindow` (held weakly)
  - `enabled: @MainActor () -> Bool`
  - `resolveCommand: @MainActor (_ event: NSEvent, _ isMainWindow: Bool) -> (label: String, isToggle: Bool)?` — preserves TinStudy's rule that command labels are suppressed for events originating in sheets (`!isMainWindow`).
  - `focusScope: @MainActor () -> FocusScopeOverlayView?` — preserves tray placement below the reticle when visible, and uses a floating `NSPanel` otherwise so sheets don't cover it.
- Lifecycle invariants: WebKit duplicate-event suppression (`event.timestamp != lastTimestamp`), password/secure-input exclusion (`NSSecureTextField`), 2.5s expiry, clear on disable/miniaturize, monitor removal on window close, no retain cycles.
- Wired in TinCode as `AppCommand.keystrokes = "⌃⌥⌘K"`, persisted in `Settings.showKeystrokes` (default `false`).

### 2.3 `FocusScopeOverlayView` / `DoubleShiftTracker`
- Double-tap-and-hold Shift draws the 68pt circular focus reticle at the pointer and hides the system cursor until Shift is released.
- Adapts stroke and shadow color to `effectiveAppearance`: `NSColor.white` in Dark appearance (identical to TinStudy), dark ink (`NSColor(Ink.text)`) in Light appearance.
- Resets `DoubleShiftTracker` and hides overlay on window resigning key, deactivation, or window close; strictly balances `NSCursor.hide()` / `NSCursor.unhide()` even on window destruction.
- Always enabled in TinCode's `WorkspaceWindow`.

## 3. Editor Typography (`Fira Code` Default)

- Update `--tm-font-mono` in `tools/tincode/kit/swift/Sources/TinCodeKit/Resources/WebRuntime/ink.css` (and rebuild via `tools/tincode/kit/web/build.mjs`, which also syncs the Explainer copy; this intentionally applies the Fira Code default + fallback stack to both TinCode and TinStudy):
  ```css
  --tm-font-mono: "Fira Code", "JetBrains Mono", "SF Mono", ui-monospace, Menlo, Monaco, "Cascadia Mono", monospace;
  ```
- Enable `font-variant-ligatures: contextual;` on `.cm-content` so Fira Code ligatures render cleanly when installed.

## 4. Vim Mode & Minimalist UI

### 4.1 Host-Advertised Vim Commands (`TinCodeKit` + `kit/web/index.js`)
Define a typed enum in `EditorModels`:
```swift
public enum EditorVimCommand: String, CaseIterable, Hashable, Sendable {
    case references, fileSymbols, workspaceSymbols, quickOpen
    case nextTab, previousTab, quickFix, renameSymbol
    case save, closeTab, saveAndClose
}
```
Add protocol requirements to `CodeEditorHost` with default implementations (`[]` and no-op):
- `var vimCommands: Set<EditorVimCommand> { get }`
- `func handleVimCommand(_ command: EditorVimCommand)`

In `kit/web/index.js`:
- Pass `vimCommands` when initializing/showing an editor page (matching `page.navigates`). Only register TinCode-specific mappings when advertised — TinStudy and read-only `SourceView` pages stay 100% unchanged.
- Existing shared Normal bindings: `gd` (definition), `gD` (peek), `gh` (expression functions), `K` (type info), `gl` (error tip), `]d`/`[d` (next/prev error), `⌃O`/`⌃I` (back/forward), `gcc` (comment).
- Advertised TinCode Normal bindings (documented in TinCode's `VimCheatSheet` extra section):
  - `gr` → `.references` (`⌃⌘U`)
  - `gs` → `.fileSymbols` (`⇧⌘O`)
  - `gS` → `.workspaceSymbols` (`⌘T`)
  - `gp` → `.quickOpen` (`⌘P`)
  - `gt` / `gT` → `.nextTab` / `.previousTab` (`⇧⌘]` / `⇧⌘[`)
  - `ga` → `.quickFix` (`⌥⌘.`)
  - `gR` → `.renameSymbol` (`⌃⌘R`)
- Advertised TinCode Ex commands (via `Vim.defineEx`):
  - `:w` → `.save` (`⌘S`)
  - `:q` → `.closeTab` (`⌘W`)
  - `:wq` → `.saveAndClose`: refactor `WindowModel.save(_ file: OpenFile) async -> Bool` to return whether the save succeeded; `:wq` awaits it and closes the original file only if saving succeeded, the tab is still open, and `!file.hasUnsavedText`. Serialize consecutive `:w`/`:q` operations on the same document so `:w` followed immediately by `:q` never races.
  - Unsupported forms (`:w!`, `:q!`, ranges, filename arguments) are rejected with a clear status message rather than silently ignored.
- Completion in Vim mode: ensure `⌃Space` triggers CodeMirror completion in Insert mode (without overriding Normal-mode `<C-Space>`), alongside `⌘.` as the reliable macOS shortcut.
- `CodeEditor.swift` validates that the message's buffer `id` matches the active buffer before dispatching; `WindowModel` routes every `EditorVimCommand` through `WindowModel.action(for:)` (honoring `formatsOnSave`, read-only/conflict/unsaved-change handling, and formatting timeout).

### 4.2 Ultra-Minimalist Chrome & Keycaps
Following [workspace.png](design/workspace.png):
- **Slim (~38pt) top toolbar** below the macOS titlebar:
  - **Left**: Fox icon (20pt) + `TinCode`, Back (`⌘[`) & Forward (`⌘]`), clickable **Component switcher menu** (shows the active detected component, e.g., `compiler`, `std`, `libs/ml`, `tools/tincode`, `TinCode`, with a dropdown to switch components — revealing its folder in `FilesPane` and setting the active component context), and clickable file breadcrumb pill (`⌘P` Quick Open).
  - **Right**: Run/Stop button (`⌘R`), `VIM` capsule pill (`⌥⌘V`), Keystrokes toggle (`⌃⌥⌘K`), and one **Shortcuts** button (`⇧⌘/`).
- **Clean left sidebar (`FilesPane`)**: No `Components` pill section — just `Files ⌘1` header with Quick Open (`⌘P`) and New File (`⌘N`) buttons, and the file tree.
- **Minimal `StatusBar`**:
  - Server status pill (clicking opens popover showing detected project root, ecosystem, command, stderr log, and Restart).
  - **Errors/warnings**: **hide error icon when error count is 0, hide warning icon when warning count is 0**; hide the `ProblemCounts` button entirely when both counts are 0 (still accessible via `⌘3`).
  - Right side: Vim mode (`NORMAL`/`INSERT`/`VISUAL`), `Ln X, Col Y`, language name.
- Audit all visible buttons across `FilesPane`, `TabBar`, `ProblemsPane`, `UsesPane`, `OutputPane`, `StatusBar`, and `Welcome` so every actionable control shows its `Keycap` (respecting `Show Hot Keys`).

## 5. Generic Workspace Detection, LSP Rooting & Running Programs (`TinCodeCore`)

### 5.1 Three Explicit Concepts

| Concept | Responsibility |
| --- | --- |
| **Workspace root** | Non-overlapping folder added to a window; owns FSEvents watching, persistence, `.tincode-workspace` config, and trust boundary |
| **Project root** | Nearest manifest directory for an open file; used as LSP `rootUri`/working directory and run working directory |
| **Toolchain location** | Executable binary and associated standard library (e.g., `build/lsp/tinfold-lsp`, `build/stage2/tinfold`, `std/` and `runtime/`), searched upward from `projectRoot` to `workspaceRoot` |

### 5.2 Data-Driven `WorkspaceDetector`
One `EcosystemProbe` table defines manifests, local toolchains, and run strategies:
- **Tinfold**: `tinfold.json` or `compiler/` + `std/` and `runtime/`
  - LSP: `build/lsp/tinfold-lsp` (or `tinfold-lsp` on `$PATH` / `~/.tinfold/bin/tinfold-lsp`), passing `home` when not beside binary.
  - Compiler for Run: `build/stage2/tinfold`, `build/stage1/tinfold`, `tinfold` on `$PATH`, or `~/.tinfold/bin/tinfold`.
  - Default entry detection: `main.tin` or `src/main.tin` in the project root (or active `.tin` file if it is named `main.tin`).
- **Swift**: `Package.swift` → `sourcekit-lsp`; Run: `swift run`.
- **Go**: `go.mod` / `go.work` → `gopls`; Run: `go run .`.
- **Rust**: `Cargo.toml` → `rust-analyzer`; Run: `cargo run`.
- **Node / TS**: `package.json` → local `node_modules/.bin/typescript-language-server --stdio` (if present); Run: `npm start` (if `scripts.start` exists).
- **Python**: `pyproject.toml` → local `.venv/bin/pyright-langserver --stdio` or `.venv/bin/pylsp` (if present).

**Authoritative upward resolution** (`WorkspaceDetector.resolveProject(for:in:language:)`):
- Walks upward from `Paths.parent(filePath)` to `workspaceRoot` (canonicalized, no depth cap) to find `projectRoot`.
- Independently walks upward from `projectRoot` to `workspaceRoot` for repo-local toolchains/`std/` and `runtime/` (so nested projects like `tools/tinstudy/server/tinfold.json` use their own `projectRoot` while finding the repo's `build/lsp/tinfold-lsp` and `std/` and `runtime/`).
- Cached and invalidated when manifest files change on disk.

### 5.3 LSP Session Lifecycle & Explicit Trust Provenance
- `LanguageServices.Key` becomes `Key(workspaceRoot: String, projectRoot: String, language: String)`:
  - Eviction checks `!roots.contains(key.workspaceRoot)` so nested `projectRoot` sessions persist across tab switches, AND manifest creation/deletion/rename/replacement (or a dropped FSEvents batch) invalidates cached project resolutions and reconciles `statuses` so obsolete project sessions are stopped, documents migrate close-before-open, and pending `choose()` / trust responses cannot resurrect invalidated assignments.
  - Guest files check `roots.contains(key.workspaceRoot)`.
  - `filesChanged(_ paths:in workspaceRoot:)` routes each changed path to every active server in that `workspaceRoot` whose `projectRoot` contains the path (or all servers in that `workspaceRoot` on a dropped FSEvents batch).
- Explicit `Candidate.Provenance` enum (`builtIn`, `userConfig`, `workspaceConfig`, `detectedExecutable`, `detectedOptions`):
  - `needsTrust` is `true` for `.workspaceConfig`, `.detectedExecutable`, `.detectedOptions`, or relative in-root commands — regardless of absolute vs. relative path spelling.
  - Symlinks on detected executables are canonicalized before the trust prompt; refusal falls back to the next candidate without the refused inferred options.

### 5.4 Running Programs (`⌘R`) & Run Configuration
- Commands:
  - `AppCommand.run = "⌘R"` — starts the program when idle, stops it when running (`Code` menu + top toolbar).
  - `AppCommand.runConfig = "⇧⌘R"` — opens the **Configure Run…** sheet (`Code` menu + Output drawer).
  - `AppCommand.output = "⌘4"` — toggles the **Output** drawer (`View` menu).
- **Pre-run save contract**:
  1. Flush pending editor edits (`await editor.flush()`). Abort if flush fails.
  2. Save dirty open files belonging to the target project using the `Bool`-returning explicit save path (prompting when manual save is required / auto-save is off).
  3. Abort execution on any failed save, unresolved conflict, or user cancellation — never run stale code.
- **Target resolution when pressing `⌘R`**:
  1. If a process is already running (or starting/stopping), `⌘R` requests stop and prevents overlapping launches.
  2. Use the workspace's saved `RunConfiguration` if present (stored as an optional field in `WorkspaceState` for backward-compatible decoding; never auto-executed on workspace restore; paths validated before launch).
  3. Otherwise auto-detect from the active component / active file's `projectRoot` (if a multi-root workspace has no active project and is ambiguous, open the Run Configuration sheet):
     - **Tinfold**: check active file if named `main.tin`, then `<projectRoot>/main.tin`, then `<projectRoot>/src/main.tin` — invoked as `<tinfold> run <entry> [-- <args...>]`.
     - **Swift**: `swift run` in `Package.swift` folder.
     - **Go**: `go run .` in `go.mod`/`go.work` folder.
     - **Rust**: `cargo run` in `Cargo.toml` folder.
     - **Node**: `npm start` when `package.json` defines `scripts.start`.
  4. **If no `main.tin` (or unambiguous entry point) is found**, open the **Run Configuration sheet**:
     - Lets the user choose an entry file from the workspace (filtered list of `.tin` files or any file), optional program arguments, working directory, or an explicit executable + arguments array (shell execution is opt-in only).
     - Offers separate **Save** (edits without running) and **Save & Run** buttons.
- **Explicit Run Execution**:
  - Explicit user-initiated Run (`⌘R`) and Run Current (`⌘↩`) execute directly without modal trust confirmation alerts (LSP background servers remain gated by `LanguageSupport` trust).
- **Process isolation & bounded `OutputPane`**:
  - Runs in its own process group (`setpgid`) managed by a dedicated `ProgramRunner` isolated from `WindowModel`; stopping or closing the window signals the entire process group (`SIGTERM`, then `SIGKILL` after 2s).
  - Drains stdout and stderr concurrently off the main thread with safe incremental UTF-8 decoding, delivers batched immutable output chunks to `@MainActor` (ignoring stale run IDs), and bounds retained output to 256 KB.
  - `OutputPane` (`.output` in `WindowModel.Drawer`) shows status/exit badge (mint 0, coral non-zero) and `Run` (`⌘R`), `Configure` (`⇧⌘R`), `Stop`, and `Clear` buttons with keycaps.

### 5.5 Quick Open Cancellation & Bounded Memory
- `PickerModel` owns an `onStop: () -> Void` hook and propagates cancellation into both detached listing and matching workers (via `withTaskCancellationHandler`) so closing the picker or superseding a query cancels in-flight work immediately.
- `FileFinder.match` checks `Task.isCancelled` and bounds intermediate results to top `limit` instead of sorting all matches.

## 6. Verification Plan

- **TinCodeKit (`swift test --package-path tools/tincode/kit/swift`)**: pure unit tests for `KeystrokeLog`, `Keystroke.Content`, `DoubleShiftTracker`, `ShortcutQuery`, `VimCheatSheet`.
- **TinStudy (`swift test --package-path tools/tinstudy/app`)**: all existing integration tests pass after switching to `TinCodeKit`.
- **Web runtime (`cd tools/tincode/kit/web && npm run build`)**: `editor.js` and `ink.css` (plus Explainer `ink.css`) build cleanly with Fira Code font stack and host-advertised Vim commands.
- **TinCodeCore (`swift test --package-path tools/tincode/src/macos --filter TinCodeCoreTests`)**:
  - `WorkspaceDetectorTests`: Tinfold root + nested `tools/tinstudy/server` project with repo toolchain/`std/` and `runtime/`, Swift/Go/Rust/Node/Python probes, symlinked projects, manifest invalidation.
  - LSP lifecycle tests: nested projects in one root, removing a root while detection/trust is pending, watched-file routing, trust prompt on detected absolute executable & inferred options + refusal fallback.
  - `ProgramRunnerTests`: auto-detecting `main.tin` vs missing `main.tin` (triggers configuration), running a process, streaming output, non-zero exit, stopping a running process, trust gating on repo-local compiler.
  - Quick Open cancellation & bounded top-K performance on 50,000 files.
- **TinCodeApp (`swift test --package-path tools/tincode/src/macos --filter TinCodeAppTests`)**:
  - `everyShortcutReachesOneMenuItem`, `appIconIsBundled`, Quick Open, zero-count error/warning icon hiding, Run Configuration sheet when no `main.tin` exists.
  - Real `WKWebView` Vim tests (Normal, Ex `:w`/`:q`/`:wq`/rejected `:w!`, Insert `⌃Space`) and verifying TinStudy / read-only source pages are unchanged.
