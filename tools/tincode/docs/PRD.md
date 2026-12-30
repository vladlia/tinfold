# TinCode and TinCodeKit

**Status:** milestones 1 to 5 are built. Items marked † were added while writing this document and still need the owner's review.

**TinCode** is a small native macOS code editor for projects in Tinfold and other languages. **TinCodeKit** is the editor that TinCode and [TinStudy](../../tinstudy/README.md) share. TinCodeKit came from TinStudy.

[Language server](../../../docs/LSP.md) · [TinStudy PRD](../../tinstudy/docs/PRD.md) · [Design decisions](../../../docs/DECISIONS.md)

## 1. Goals and scope

- Open one or more folders, and edit with fast, accurate language support.
- Give Tinfold first-class support, including the source popup from TinStudy.
- Show the shortcut beside each action, so that nobody has to learn them first.
- Keep one editor implementation for both apps.

**Not in V1:** an integrated terminal, Git UI, split panes, a debugger (DAP) and custom keybindings. TinCode has no background HTTP server.

### Terms

| Term | Meaning |
| --- | --- |
| **Root** | A top-level folder of a workspace |
| **Workspace** | The set of roots in one window, with its tabs and layout |
| **Buffer** | The text of an open file, which can differ from the file on disk |
| **Preview tab** | A tab with an italic title that the next opened file replaces |
| **Peek** | The read-only popup that shows a definition without leaving the current file |
| **Session** | One running language server for one root |

## 2. Repository layout

| Path | Contents |
| --- | --- |
| `tools/tincode/kit/web/` | The CodeMirror 6 runtime, its page and styles, and the esbuild script |
| `tools/tincode/kit/swift/` | The `TinCodeKit` SwiftPM package |
| `tools/tincode/src/macos/` | The macOS app. Other platforms can sit beside it later |
| `tools/tincode/src/macos/Icon/` | The app icon, its drawings and the script that builds it |
| `tools/tincode/run.sh` | Builds and opens the app |
| `tools/tincode/docs/` | This document |

The products are `TinCode.app` and the command `tincode`. Both apps use TinCodeKit as a local package dependency.

### Swift targets †

| Package | Target | Contents | May import |
| --- | --- | --- | --- |
| TinCodeKit | `EditorModels` | Positions, ranges, diagnostics, completions, hovers and sources | Foundation |
| TinCodeKit | `TinCodeKit` | `CodeEditor`, the peek, `Ink`, `Keycap` and shortcuts | `EditorModels`, SwiftUI, WebKit |
| TinCode | `TinCodeCore` | Workspaces, files, ignore rules, search and the LSP client | `EditorModels`, Foundation |
| TinCode | `TinCodeApp` | Windows and views | All of the above |

`EditorModels` is separate because `TinStudyProtocol` uses these types and has no UI.

## 3. TinCodeKit

### 3.1 What moves out of TinStudy

| Today, in `tools/tinstudy/` | Destination | What has to change |
| --- | --- | --- |
| `editor/` | `web/` | Paths in `build.mjs` |
| `WebRuntime/editor.{html,js}`, `editor-licenses.txt` | `TinCodeKit` resources | The loader and `bundle.sh` |
| `WebRuntime/ink.css` | `TinCodeKit` resources | The Explainer's `index.html` uses it too. See below |
| `TinStudyCore/EditorDiagnostics.swift`, `EditorCompletion.swift` | `EditorModels` | Nothing but access levels |
| `CodeEditor.swift` | `TinCodeKit` | Uses `WorkspaceModel` directly. Needs the host protocol below |
| `SourceBrowser.swift`, `SourceView.swift` | `TinCodeKit` | Use `WorkspaceModel`, `ItemRef` and `PracticeCommand` |
| `Ink.swift` | `TinCodeKit` | Nothing in milestone 1 |
| `Keycap.swift` | `TinCodeKit` | Takes a `PracticeCommand` |
| Key parsing in `Shortcuts.swift` | `TinCodeKit` | The command list stays in TinStudy |

Lessons, tests, the debugger's logic, drawing and `PracticeCommand` stay in TinStudy. The runtime keeps the debugger decorations as an optional feature that only TinStudy turns on.

**`ink.css` has one source.** The kit's build also writes the copy that the Explainer loads, and a test checks that the two are equal. †

**Resources in a signed app.** TinStudy first looks for the page in `Contents/Resources/WebRuntime`, then in the SwiftPM bundle. The kit keeps this order, and both bundle scripts copy the kit's resources there.

### 3.2 Host protocol †

The kit never imports an app's model. An app gives it a host that:

- supplies the text, cursor, scroll position, read-only state, diagnostics and optional decorations
- receives edits, cursor moves, focus and breakpoint clicks
- answers requests for completion, hover, signature help and source
- decides where a definition opens: TinStudy uses the peek, and TinCode uses the main editor
- can add actions to the peek: only TinCode has ⌘↩

Each shortcut set is an enum of the app that conforms to a small protocol with `keys` and `label`. `Keycap`, the menus and the shortcut guide work with any such set.

### 3.3 Web runtime

- One offline bundle built by esbuild, with licenses. No network access, under the present Content Security Policy.
- Tinfold highlighting is a `StreamLanguage` whose keywords and types come from `compiler/src/tables.tin` and `compiler/src/tables/wellknown.tin`. Neither list is copied by hand.
- Other languages use `@codemirror/lang-*`, then `@codemirror/legacy-modes`. Unknown files open as plain text.
- LSP semantic tokens, where a server has them, draw over the syntax colors.
- It includes Vim mode, the diagnostics gutter, hover, completion, signature help and the peek.
- Source text and server output are never interpreted as HTML.

### 3.4 Requirements the first runtime didn't meet

TinStudy's editor was written for one short exercise. TinCode needs these changes, without changing what TinStudy does. Milestone 2 made all of them except the kinds of diagnostics, which milestone 3 adds:

| Behavior in milestone 1 | Requirement |
| --- | --- |
| Sends the whole text to Swift on every edit, cursor move and scroll | Send only the changes of an edit, with a version number. Send cursor and scroll without text † |
| Completion and hover requests carry the whole text | Carry the document version and position † |
| Resets the editor to show other text, which drops undo history | Keep one `EditorState` for each open buffer in one web view per window, so undo survives tab switches † |
| Shows every diagnostic as an error | Show error, warning, information and hint, and fade unnecessary code |
| `Ink` and `editor.html` contain fixed dark colors | Use named colors with a light and a dark value |
| Highlights Tinfold only | Choose the language for each buffer |

Swift holds the authoritative text of each buffer. If the web process ends, the app reloads the page from Swift's copy. Unsaved text survives, but undo history does not. †

Positions are zero-based lines and UTF-16 code units, as in CodeMirror, Swift's `utf16` view and the LSP default.

## 4. TinCode application

macOS 15 or later, SwiftUI and Swift 6, with CodeMirror 6 in `WKWebView`.

### 4.1 Windows and workspaces

- Each window holds one workspace with one or more roots.
- A root can't be inside another root. Compare canonical paths, so that symbolic links can't hide an overlap. The message names both folders.
- The app saves the roots, open tabs, expanded folders and window frame of each workspace, and restores them.
- **Open Folder**, **Add Folder to Workspace** † and **Open Recent** are in the File menu. A workspace can also be saved as a `.tincode-workspace` file.

A workspace file is JSON. Relative paths start at the file's folder: †

```json
{
  "folders": ["compiler", "../notes"],
  "languages": {}
}
```

`languages` holds the [overrides for this workspace](#51-configuration). Tabs and window positions are personal, so they stay in Application Support and never in this file. †

The command line accepts folders, a workspace file, or files with an optional position: †

```text
tincode compiler lib
tincode project.tincode-workspace
tincode compiler/src/main.tin:120:8
```

A folder that is already open brings its window forward. A file opens in the window whose root contains it.

A file has at most one buffer in the app, even if two windows have the same root. Opening it again brings its tab forward. Otherwise, two windows could save over each other. †

### 4.2 File tree

- Each root is a collapsible section.
- Files that `.gitignore` excludes are hidden, and a shortcut shows them. One matcher serves the tree, Quick Open and the search fallback. †
- Create, rename, move to Trash and reveal in Finder all work from the keyboard. Deleting always uses the Trash.
- FSEvents keeps the tree up to date. A folder's contents are read when it is first expanded. †

### 4.3 Tabs

- A single click in the tree, or a jump to a definition, opens a preview tab.
- Editing, double-clicking or **Keep Tab** makes it permanent.
- ⌘W closes a tab, and ⇧⌘T reopens the last closed one with its cursor and scroll position.

### 4.4 Saving

Auto-save is on by default. It writes 1.5 seconds after the last edit, and at once on a tab switch, when the window loses focus and on quit. ⌘S saves immediately. Undo history survives every save.

- **Format on Save** is optional and runs only on ⌘S. An auto-save never changes the text under the cursor. A server that fails or takes more than two seconds doesn't stop the save. †
- Writes are atomic, and keep permissions, line endings and symbolic links. †
- If a write fails, the tab stays marked as unsaved and a banner says why. †
- **Closing never loses text.** Closing a tab or window, or quitting, saves first if auto-save is on. If auto-save is off, the save fails or a conflict is open, the app asks: **Save**, **Discard** or **Cancel**. After a failed save, the tab stays open. During a conflict, **Save** means **Keep Mine**. †

When a file changes on disk:

| Buffer | Result |
| --- | --- |
| No unsaved edits | Reload as one undoable change, and keep the cursor and scroll position |
| Unsaved edits | Show a banner with **Reload** and **Keep Mine**. Auto-save for this file stops until the user chooses † |
| File deleted or moved | Keep the buffer and mark the tab. Auto-save doesn't create the file again † |

Check the file on disk just before each write too, because an FSEvents notice can arrive late. †

TinCode edits UTF-8 text. It opens other encodings and files over 10 MB as read-only, and doesn't open binary files. †

### 4.5 Status bar

It shows the language, server state, `Ln, Col`, Vim mode, and the numbers of errors and warnings. The server state is **starting**, **ready**, **error** or **not found**. Clicking it shows the server's stderr and a **Restart** button.

## 5. Language support

### 5.1 Configuration

A built-in table lists common languages with their file extensions and server commands. Two layers extend it, and the later one wins for each value of a language, so a workspace can change only the options: †

1. `~/.config/tincode/languages.json`
2. `languages` in the workspace file

A server path in Settings is the same setting as the one in `languages.json`: Settings edits that file. †

```json
{
  "tinfold": {
    "extensions": ["tin"],
    "command": ["tinfold-lsp"],
    "initializationOptions": { "lint": true }
  }
}
```

A command with a relative path, such as `build/lsp/tinfold-lsp`, is inside the root. † A broken file doesn't keep any text from opening: the status bar says what is wrong.

The app has no special case for a language's name. What a server can do comes only from the capabilities it sends.

**Finding a server.** An app opened from Finder doesn't get the shell's `$PATH`. TinCode asks the login shell for it once at launch, without blocking the window. †

**Finding `tinfold-lsp`.** Use the configured path, then `build/lsp/tinfold-lsp` in a root, then `$PATH`, then `~/.tinfold/bin/tinfold-lsp`. The server finds `lib/` beside its toolchain or in the root. Otherwise, pass `libraryRoot` as an [initialization option](../../../docs/LSP.md#5-configuration-and-protocol-surface).

**Trust.** † A workspace file and a root's `build/` folder can both name a program to run, and either can come from a downloaded repository. Server options can make some servers run programs too. TinCode therefore asks before it uses a server from `build/` or any `languages` entry of a workspace file, and shows the full command and options. It remembers the answer for that root, and asks again if the command or options change. After a no, it uses the next server it finds and ignores the workspace's entry. Servers from `$PATH` and the user's own configuration need no question, and neither does a `languages` entry with only `extensions`. **Restart** in the status bar asks again about refused servers.

### 5.2 Sessions

- A session starts when the first file of its language opens. There is one for each language and root. Languages that name the same server, such as TypeScript and JavaScript, share it within a root. †
- The client speaks JSON-RPC over stdio, in Swift.
- A file outside every root, such as a library file reached by a jump, uses the session it was reached from. If there is none, it opens read-only.
- Quitting or closing a window sends `shutdown` and `exit`, then stops the process if it doesn't end in two seconds. †
- A server that crashes restarts after a short delay. After three crashes in a minute, it stays stopped until the user restarts it. †
- Changes are sent before any request that depends on them. An answer about an older version of the text is dropped, and an edit cancels the questions that still wait. †
- A server that doesn't answer `initialize` in 30 seconds, or that stops reading for 10, counts as crashed. †
- Changes on disk go to the servers that ask for them, except those in ignored folders. TinCode doesn't filter them by the server's patterns. †
- TinCode asks for completions without snippets, because it has no fields to fill in. It applies the further edits of an item, such as a new import, in the same undo step. †
- Editing never waits for a server.

### 5.3 Features in V1

- Diagnostics: underlines, error stepping with tips, and the Problems pane
- Hover and type info, completion and signature help
- Definition, references and rename
- Document and workspace symbols
- Formatting, code actions and quick fixes
- Semantic tokens

A feature is available only if the server's capabilities include it. Otherwise, its command is disabled with a short reason. **Rename** and other edits across files show the affected files before they change anything. † They edit open buffers through the editor, so undo works there, and write the other files to disk.

Files can change while the preview is open. Just before applying the edits, TinCode checks the version of each buffer and the content of each file on disk. If any has changed, also an open one on disk, it applies nothing and asks the server for a new preview. If the name isn't at its place any more, the reader must rename it again. If a write fails partway, it lists the files that did and didn't change. †

A code action that changes only the present file is applied without a preview, because one undo takes it back. Actions that run a command of the server aren't offered, even if they also have an edit. TinCode also refuses edits that create, move or delete files, and edits to a file with unsaved text in another window. †

If the text changes during a search for references, TinCode searches again while the name is still at the same place. The status bar shows the progress of a search and can stop it. It also brings the results back after another pane took their place. †

### 5.4 Additions to `tinfold-lsp`

V1 includes every feature above for Tinfold. [Milestone 4](#milestone-4-complete-tinfold-lsp) added those that the server lacked. [LSP](../../../docs/LSP.md#slice-4--the-whole-root) describes them and has the measurements:

| Feature | Before milestone 4 | Required in V1 |
| --- | --- | --- |
| References | Open documents and the files they import | Every use in the root, including files that aren't open |
| Rename | The same files as references | Every use in the root, or an error that says why not |
| Workspace symbols | None | Functions, types, constants and methods in all files of the root |
| Code actions | None | Quick fixes for unused imports, unused locals and missing imports |
| Semantic tokens | None | The whole document, from the compiler's index |
| Changed files | No handler for `workspace/didChangeWatchedFiles` | Changes on disk update diagnostics and every feature above |
| `tinfold/source` | Works, but isn't advertised | `experimental.sourceRequest` holds its name, which TinCode reads † |

Rules for this work: †

- **Uses come from the compiler's index**, never from a text search. The import graph of the root decides which files to check.
- **A rename is complete or refused.** If a file that might use the name can't be checked, the server returns an error that names the file. The same applies if the new name would clash with another one.
- **Unsaved text wins** over the file on disk in every answer.
- **Background work gives way to typing.** Indexing the root runs in small steps between messages, so diagnostics and completion keep their [latency targets](../../../docs/LSP.md#44-profiling-latency-targets-and-async-escalation). References and rename also check files in small steps, so typing goes on while they run. TinCode shows progress and can stop them with `$/cancelRequest`. An edit that affects the answer starts the search again.
- **Memory is bounded.** The server doesn't keep a full index for each file that isn't open. It keeps the import graph and symbol list, and checks files again when a request needs them.

References and rename cover one root, because each root has its own session. If a workspace has several roots, the rename preview says that the others aren't searched.

Auto-import completions and inlay hints, also in [phase 5](../../../docs/LSP.md#phase-5--extended-ide-features) of the server's plan, stay out of V1.

## 6. Navigation

### 6.1 Main editor

⌃⌘J, ⌘-click and `gd` in Vim mode go to the definition in the main editor. ⌘[ and ⌘] move through the history across files, as do ⌃O and ⌃I in Vim mode. If a name has several definitions, they appear in the same pane as references. † ⌃⌘↓ and ⌃⌘↑ go to the next and previous error and open its tip. Vim mode also has `gD` for the peek, `K` for type info, `]d` and `[d` for errors and `gl` for the error tip. The shortcut guide includes TinCodeKit's Vim cheat sheet.

### 6.2 Peek

⌥⌘I opens the function, type or module under the cursor in a read-only editor above the window. It behaves as in TinStudy, with type info, search and the file's own line numbers.

| Key | Action |
| --- | --- |
| ⇧⌘M | Show the whole file |
| ⌘[ and ⌘] | Back and forward within the peek |
| ⌃⌘J | Go to a definition within the peek |
| ⌘↩ | Open the file in the main editor at the same line, column and scroll position |
| Esc | End a search or selection, then close |

The peek shows part of a file, without its common indentation. ⌘↩ therefore converts the position to the file's own coordinates, and keeps the cursor's line at the same height on screen. †

A server that doesn't advertise a `sourceRequest` still gets a peek. † TinCode asks for the definition, then for the document symbols of that file, and shows the smallest symbol that contains the definition. Without symbols, it shows the whole file at that line.

### 6.3 Finding things

- **Quick Open** matches file names in all roots.
- **Command Palette** (⇧⌘P, Go menu) shows commands with shortcuts and highlights matches as you type. It ranks exact names, word prefixes in either order, initials and fuzzy matches. Try `fi in` for Find in Files or `gtd` for Go to Definition. Arrow keys skip unavailable commands. Return runs the selection and Esc dismisses the palette.
- **Project Search** uses `rg` if it is installed, and otherwise a Swift search. Both must return the same matches for plain text. For regular expressions, the fallback uses Swift's syntax, and the search field says so. †
- Results appear as they are found, and a new search stops the last one. †

## 7. Shortcuts

Every pane header, toolbar button and action bar shows its shortcut as a keycap. A setting hides them. The shortcut guide, menus, palette and keycaps all read the same table, so they can't disagree.

| Command | Keys | Command | Keys |
| --- | --- | --- | --- |
| Files | ⌘1 | Go to definition | ⌃⌘J |
| Editor | ⌘2 | Peek source | ⌥⌘I |
| Problems | ⌘3 | Back, forward | ⌘[ ⌘] |
| Quick Open | ⌘P | Next, previous error | ⌃⌘↓ ⌃⌘↑ |
| Command Palette | ⇧⌘P | Error tip | ⇧⌘E * |
| Project Search | ⇧⌘F | Type info | ⌘I * |
| Shortcut guide | ⇧⌘/ | Autocomplete | ⌘. * |
| Settings | ⌘, | Toggle comment | ⌘/ * |
| Save | ⌘S | Find in file | ⌘F * |
| Close tab | ⌘W | Vim mode | ⌥⌘V * |
| Reopen tab | ⇧⌘T | | |

\* The same keys as in TinStudy.

These commands had no agreed keys. Proposed: †

| Command | Keys | Command | Keys |
| --- | --- | --- | --- |
| Open Folder | ⌘O | Symbols in file | ⇧⌘O |
| New file, new folder | ⌘N ⇧⌘N | Symbols in workspace | ⌘T |
| New window | ⌥⌘N | References | ⌃⌘U |
| Rename file, in the tree | ↩ | Rename symbol | ⌃⌘R |
| Move to Trash, in the tree | ⌘⌫ | Quick fix | ⌥⌘. |
| Reveal in Finder | ⌥⌘R | Signature help | ⇧⌘I |
| Show ignored files | ⇧⌘. | Format | ⌥⌘L |
| Next, previous tab | ⇧⌘] ⇧⌘[ | Keep Tab | ⌥⌘K |

The app handles its shortcuts before the web view does. CodeMirror otherwise uses ⌘[ and ⌘] to indent, and ⌘I to extend the selection. Tab and Shift-Tab still indent.

## 8. Appearance and settings

The `Ink` palette gets a light version, and TinCode follows the system unless the user chooses one. TinStudy stays dark.

Use ⌘+ (or ⌘=) and ⌘− to resize text and controls together across TinCode windows. Zoom changes in 10% steps from 70% to 150% and persists between launches. ⌘0 restores actual size. These commands also appear in View and the command palette.

Settings (⌘,) cover the theme, font, indentation, Vim mode, auto-save, Format on Save, keycaps and language server paths. Each setting applies to open windows at once. †

## 9. Performance

Targets on an Apple silicon Mac with a release build. † They follow the project's [five goals](../../../docs/DECISIONS.md#13-what-every-solution-optimizes-for), and each milestone records its measured values:

| Measure | Target |
| --- | --- |
| Key press to text on screen, 10,000-line file | Under 16 ms at the 95th percentile |
| Switch to an open tab | Under 50 ms |
| Launch to an editable restored workspace | Under 1 s |
| Quick Open results, 50,000 files | Under 50 ms per key press |
| Text sent to Swift for one typed character | The change only, whatever the file size |

### Measured in milestone 2

A release build with a 10,000-line Rust file, on the owner's Mac:

| Measure | Value |
| --- | --- |
| Key press until the text is laid out, without drawing | 2 ms median, 14 ms at the 95th percentile |
| Switch to an open tab | 6 ms median, 19 ms at the 95th percentile |
| Create a window with an editable page, without starting the process | 0.35 s |
| Message to Swift for one typed character | Under 300 characters |

The new languages make the page larger for TinStudy too:

| | Before | After |
| --- | --- | --- |
| `editor.js` | 541 KB | 1,065 KB |
| Load the page and show a text, median of 20 | 27 ms | 40 ms |

### Measured in milestone 3

The same setup and file, with a scripted server attached:

| Measure | No server | Changes only | Whole text |
| --- | --- | --- | --- |
| Key press until the text is laid out, without drawing, 95th percentile | 1 ms | 1 ms | 1 ms |
| Work on the main thread for one edit, 95th percentile | 0.12 ms | 0.08 ms | 0.06 ms |

The columns are the kinds of synchronization a server can ask for. For the whole text, TinCode sends one copy for all edits within 200 ms. `editor.js` grew by 2 KB.

### Measured in milestone 5

`editor.js` grew by 1.5 KB. The other measures weren't taken again.

## 10. Milestones

### Milestone 1: extract TinCodeKit

Move the code in [section 3.1](#31-what-moves-out-of-tinstudy). TinStudy must look and behave exactly as before.

Done when:

- `tools/tinstudy` has no copy of the moved code, and TinCodeKit doesn't mention lessons, problems or `PracticeCommand`
- `swift test` passes in `tools/tincode/kit/swift` and `tools/tinstudy/app`. The second needs the server from `tools/tinstudy/server/build.sh`
- `swift scripts/eval-editor.swift` passes from `tools/tinstudy`, with its page path updated
- `scripts/bundle.sh` makes an app whose editor, peek and Explainer work when it is opened from outside the checkout
- TinStudy's README and `docs/DEBUGGER-PROTOCOL.md` have the new paths

### Milestone 2: edit a project

Windows, roots, tree, tabs, saving, conflicts, themes and the incremental bridge from [section 3.4](#34-requirements-the-first-runtime-didnt-meet).

Done when tests cover overlapping roots, every row of the disk change table, failed writes, closing a tab, a window and the app with unsaved text, one file in two windows, undo after a tab switch and recovery after the web process ends.

### Milestone 3: language servers

Configuration, trust, sessions, the status bar, diagnostics, the Problems pane, hover, completion, signature help and formatting.

Done when tests with a scripted fake server cover crashes, late answers, missing capabilities and refused trust, and a test with the real `tinfold-lsp` covers `compiler/src`.

### Milestone 4: complete `tinfold-lsp`

Symbols, code actions, semantic tokens, references and rename from [section 5.4](#54-additions-to-tinfold-lsp). The work is in `tools/lsp/` and, where the index needs more facts, `compiler/src/ide/`. It doesn't depend on milestones 1 to 3 and can run beside them. Zed gets the same features.

Build it in this order:

1. **Root index:** the import graph, changed files and the advertised `tinfold/source`
2. **References**, then **rename**, which uses the same search
3. **Workspace symbols**
4. **Code actions**
5. **Semantic tokens**

Done when:

- `tools/lsp/test_lsp.py` and `test_root.py` cover each feature, including uses in files that aren't open, unsaved edits, files changed on disk and UTF-16 positions
- renaming a function that several closed files of a fixture use leaves a project that passes `tinfold check`
- a rename is refused, with nothing changed, if an importer doesn't parse or the new name clashes
- applying each quick fix removes its diagnostic, and the file still passes `tinfold check`
- edits and completions are answered while a references request runs, and a cancelled request stops
- `bench_lsp.py` shows no slower diagnostics, completion or hover, and records the time for references and workspace symbols in `compiler/src`
- `test_lsp_memory.py` finds no leaks, and the peak for `compiler/src` is recorded before and after
- `scripts/selfhost.sh` passes if `compiler/src` changed
- `docs/LSP.md` describes the new behavior and no longer lists it as planned

### Milestone 5: navigation

Definitions, history, the peek with ⌘↩, and TinCode's side of references, rename, symbols, code actions and semantic tokens. The Tinfold tests need milestone 4.

Done when:

- a peek opens in the main editor at the same place for an indented method, a whole module and a library file
- each feature of milestone 4 works in TinCode with the real `tinfold-lsp`, including a rename that changes both open and closed files
- a rename changes nothing if a buffer or a file on disk changed after its preview

### Milestone 6: finding and finishing

Quick Open, the palette, Project Search, the shortcut guide, settings, the `tincode` command, the app bundle and the performance targets.

Done when both search engines return the same matches on a shared fixture, and a test finds no two commands with the same keys in the same context.
