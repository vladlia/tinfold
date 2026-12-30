# TinCodeKit

The code editor that [TinStudy](../../tinstudy/README.md) and [TinCode](../docs/PRD.md) share. It works offline.

- `web/` has the CodeMirror runtime. Its build reads Tinfold's keywords and types from the compiler's tables.
- `swift/` is a Swift package. `EditorModels` has plain values, such as diagnostics and positions. `TinCodeKit` has `CodeEditor`, the source popup, the `Ink` colors and keycaps.

An app conforms to [`CodeEditorHost`](swift/Sources/TinCodeKit/CodeEditorHost.swift) to supply the text and answer questions about it. The package knows nothing about the app.

## Trying it

```sh
tools/tincode/run.sh [--web] [folder or file...]
```

This builds TinCode and opens it. **It saves your edits by itself** unless you turn off **File > Auto-Save**. `--web` rebuilds the runtime first. For Tinfold files, build the language server with `tools/lsp/build.sh`.

To try it without changing the windows it restores, set `TINCODE_STATE` to another folder.

## Changing the runtime

After editing `web/index.js`, run `npm ci && npm run build` in `web/`. This writes `editor.js` and its licenses into the Swift package. Commit them with your change.

The page and its colors are `editor.html` and `ink.css` in `swift/Sources/TinCodeKit/Resources/WebRuntime/`. After editing `ink.css`, run the build too, because it updates the copy that TinStudy's Explainer uses.

## Tests

Run `swift test` in `swift/`. The tests that drive the editor in a window are in `tools/tincode/src/macos` and `tools/tinstudy/app`, and `swift scripts/eval-editor.swift` in `tools/tinstudy` checks the page alone.

An app that is signed and moved needs the files of `WebRuntime` in its `Contents/Resources/WebRuntime`, as `tools/tinstudy/scripts/bundle.sh` does.
