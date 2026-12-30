import {activeHoles, holeKeys, clearHoles} from "./call-plan.mjs"
import {showFunctions, dismissFunctions} from "./functions.js"
import {
  createGitExtensions, diffCompartment, diffExtensionsFor, dismissInlineGitDiff,
  jumpToGitChange, setGitHunksEffect, toggleInlineDiffAtCursor
} from "./git.js"
import {basicSetup, EditorView} from "codemirror"
import {languages} from "./languages.js"
import {autocompletion, acceptCompletion, closeCompletion, completionStatus, startCompletion} from "@codemirror/autocomplete"
import {Annotation, Compartment, EditorState, Prec, StateEffect, StateField, Text, countColumn} from "@codemirror/state"
import {keymap, Decoration, WidgetType, lineNumbers, hoverTooltip} from "@codemirror/view"
import {indentWithTab, isolateHistory, redo, undo} from "@codemirror/commands"
import {StreamLanguage, indentUnit, HighlightStyle, syntaxHighlighting} from "@codemirror/language"
import {setDiagnostics, lintGutter, forEachDiagnostic} from "@codemirror/lint"
import {tags} from "@lezer/highlight"
import {vim, Vim, getCM} from "@replit/codemirror-vim"

const keywords = new Set(TIN_KEYWORDS), types = new Set(TIN_TYPES)
const tinfold = StreamLanguage.define({
  startState: () => ({depth: 0}),
  token(stream, state) {
    if (stream.eatSpace()) return null
    if (stream.match("//")) { stream.skipToEnd(); return "comment" }
    const word = stream.match(/^@?[A-Za-z_]\w*/)
    if (word) return keywords.has(word[0]) ? "keyword" : types.has(word[0]) ? "typeName" : "variableName"
    if (stream.match(/^\d[\w_]*/)) return "number"
    if (stream.match(/^"([^"\\]|\\.)*"?/)) return "string"
    const ch = stream.next()
    if (ch === "{") state.depth++
    if (ch === "}") state.depth = Math.max(state.depth - 1, 0)
    return null
  },
  indent(state, text) { return 4 * Math.max(0, state.depth - Number(text.startsWith("}"))) },
  languageData: {indentOnInput: /^\s*\}$/, commentTokens: {line: "//"}}
})
const colors = syntaxHighlighting(HighlightStyle.define([
  {tag: tags.keyword, color: "var(--tm-syn-kw)"},
  {tag: tags.typeName, color: "var(--tm-syn-type)"},
  {tag: tags.number, color: "var(--tm-syn-num)"},
  {tag: tags.string, color: "var(--tm-syn-str)"},
  {tag: tags.comment, color: "var(--tm-syn-com)", fontStyle:"italic"},
  // Only languages other than Tinfold use these.
  {tag: [tags.tagName, tags.heading], color: "var(--tm-syn-kw)"},
  {tag: [tags.className, tags.attributeName, tags.propertyName], color: "var(--tm-syn-type)"},
  {tag: [tags.bool, tags.null, tags.atom], color: "var(--tm-syn-num)"},
  {tag: [tags.regexp, tags.link], color: "var(--tm-syn-str)"}
]))
const mode = new Compartment()
const syntax = new Compartment()
const highlighting = language => language === "tinfold" ? tinfold : languages[language]?.() ?? []
let view
// The host's ID for the text on screen.
let shown = ""
// The open texts by ID. The host has a copy of each and gets only the changes.
// `version` counts the changes, so that both sides know when an answer is out of date.
const buffers = new Map()
let buffer
// Marks a change that the host made because the file changed on disk.
const reload = Annotation.define()

function post(message, doc = shown) {
  window.webkit.messageHandlers.editor.postMessage({...message, doc})
}
function place({doc, selection: {main: {head}}}, scroll) {
  const line = doc.lineAt(head)
  return {line: line.number, column: head - line.from + 1, cursor: head, scroll}
}
// A position as language servers count it.
function lspPlace(doc, offset) {
  const line = doc.lineAt(offset)
  return [line.number - 1, offset - line.from]
}
function lspChanges(doc, edits) {
  return edits.map(([line, character, endLine, endCharacter, text]) =>
    smallestChange(doc, lspOffset(doc, line, character), lspOffset(doc, endLine, endCharacter), text))
}
function postPlace() {
  post({place: place(view.state, view.scrollDOM.scrollTop)})
}
function postEdit(target, {changes, startState: {doc}, state}, scroll, reloaded) {
  const edits = []
  changes.iterChanges((from, to, _from, _to, text) => edits.push(
    [from, to, text.toString(), [...lspPlace(doc, from), ...lspPlace(doc, to)]]))
  post({edit: {version: target.version++, edits, reloaded}, place: place(state, scroll)}, target.id)
}
function editorExtensions(language, useVim, useGit) {
  return [activeHoles, holeKeys, debugMode.of([]), lintGutter(),
    useGit ? createGitExtensions(post) : [],
    lineNumbers({domEventHandlers:{mousedown(view,line) {
      if (useGit) {
        const lineNum = view.state.doc.lineAt(line.from).number
        const pos = view.state.doc.line(lineNum).from
        view.dispatch({selection: {anchor: pos}})
        if (toggleInlineDiffAtCursor(view)) return true
      }
      post({breakpoint:view.state.doc.lineAt(line.from).number})
      return true
    }}}),
  Prec.high(keymap.of([{key: "Ctrl-Space", run: v => {
    const vimState = getCM(v)?.state.vim
    if (vimState && !vimState.insertMode) return false
    return startCompletion(v)
  }}])),
  mode.of(useVim ? Prec.high(vim()) : []), basicSetup,
    // The host counts the same characters, so a carriage return has to stay one. Pasted text gets plain line ends.
    EditorState.lineSeparator.of("\n"),
    EditorView.clipboardInputFilter.of(text => text.replace(/\r\n?/g, "\n")),
    autocompletion({override: [lspCompletionSource], activateOnTyping: true}),
    hoverTooltip(lspHoverTooltip, {hoverTime: 350}),
    keymap.of([
      {key: "Tab", run: acceptCompletion},
      {key: "Escape", run: v => dismissInlineGitDiff(v) || dismissTypeInfo() || dismissSignature() || dismissErrorTooltip()},
      indentWithTab
    ]),
    syntax.of(highlighting(language)), colors, tokenMarks, indentUnit.of("    "),
    navigates ? historyKeys : [],
    EditorView.domEventHandlers({mousedown: (event, view) => navigates && goToClick(event, view)}),
    EditorView.updateListener.of(update => {
      if (update.docChanged || update.selectionSet) {
        dismissFunctions()
        dismissTypeInfo()
        dismissErrorTooltip()
      }
      if (update.docChanged) {
        postEdit(buffer, update, view.scrollDOM.scrollTop, update.transactions.some(t => t.annotation(reload)))
        askTokensSoon()
      } else if (update.selectionSet) postPlace()
      followSignature(update)
      if (update.docChanged) {
        if (shouldAutoTriggerOnChange(update)) {
          queueMicrotask(() => startCompletion(update.view))
        } else if (completionStatus(update.state)) {
          const pos = update.state.selection.main.head
          const line = update.state.doc.lineAt(pos)
          if (!canAutoCompleteBefore(line.text.slice(0, pos - line.from))) {
            queueMicrotask(() => closeCompletion(update.view))
          }
        }
      }
    })]
}
// Makes a text ready, with an undo history of its own.
window.addEditor = ({id, text, version = 0, cursor = 0, scroll = 0, language, vim: useVim, gitEnabled: useGit = false}) => {
  buffers.set(id, {id, version, scroll, vim: useVim, gitEnabled: !!useGit, state: EditorState.create({
    doc: Text.of(text.split("\n")),
    selection: {anchor: Math.min(Math.max(0, cursor | 0), text.length)},
    extensions: editorExtensions(language, useVim, !!useGit)
  })})
}
// Whether the host opens other files here. Then a click with Command goes to a definition, and Vim's ⌃O and ⌃I
// go through the places in all files.
let navigates = false
// `text` is null if the page still has the text, with its undo history. `open` lists the texts to keep.
window.showEditor = page => {
  const {id, text = null, vim: useVim, open = [id], position} = page
  dismissTypeInfo()
  dismissSignature()
  dismissErrorTooltip()
  preview.remove()
  dismissFunctions()
  clearHoles(view)
  if (buffer) {
    buffer.state = view.state
    buffer.scroll = view.scrollDOM.scrollTop
  }
  window.keepEditors(open)
  navigates ||= !!page.navigates
  if (Array.isArray(page.vimCommands) && page.vimCommands.length) {
    mapHostVimCommands(page.vimCommands)
  }
  if (text !== null) window.addEditor(page)
  buffer = buffers.get(id)
  shown = id
  if (view) view.setState(buffer.state)
  else {
    view = new EditorView({state: buffer.state, parent: document.body})
    view.dom.addEventListener("focusin", () => post({focus: true}))
    view.scrollDOM.addEventListener("scroll", postPlace)
  }
  if (buffer.vim !== useVim) window.setVim(useVim)
  else followVim()
  // The editor has its full height only after it has measured itself.
  view.coordsAtPos(0)
  view.scrollDOM.scrollTop = buffer.scroll
  if (position) window.moveEditorCursor(...position)
  postPlace()
  askTokens()
}
// The part of a new text that differs from the old one.
function smallestChange(doc, from, end, text) {
  const old = doc.sliceString(from, end), shorter = Math.min(old.length, text.length)
  let start = 0, tail = 0
  while (start < shorter && old[start] === text[start]) start++
  while (tail < shorter - start && old.at(-1 - tail) === text.at(-1 - tail)) tail++
  // Don't cut a character that has two code units.
  if (start && /[\uD800-\uDBFF]/.test(old[start - 1])) start--
  if (tail && /[\uDC00-\uDFFF]/.test(old.at(-tail))) tail--
  return {from: from + start, to: end - tail, insert: text.slice(start, text.length - tail)}
}
// Makes `edits` as one change that can be undone. Each is a range of lines and characters with its new text.
// Refuses if the reader has typed since `version`.
window.editEditorText = (id, version, edits, isReload) => {
  const target = buffers.get(id)
  if (target?.version !== version) return false
  const onScreen = target === buffer, state = onScreen ? view.state : target.state, {doc} = state
  const parts = lspChanges(doc, edits)
  const changes = state.changes(parts)
  if (changes.empty) return true
  // A cursor inside new text stays on its line and column.
  const {head} = state.selection.main
  const selection = parts.some(({from, to}) => head > from && head < to)
    ? {anchor: lspOffset(changes.apply(doc), ...lspPlace(doc, head))} : undefined
  const change = state.update({
    changes, selection, filter: false,
    annotations: [...(isReload ? [reload.of(true)] : []), isolateHistory.of("full")]
  })
  if (onScreen) view.dispatch(change)
  else {
    target.state = change.state
    postEdit(target, change, target.scroll, isReload)
  }
  return true
}
window.setVim = enabled => {
  buffer.vim = enabled
  view.dispatch({effects: mode.reconfigure(enabled ? Prec.high(vim()) : [])})
  followVim()
}
// Each text on screen has its own state of Vim.
function followVim() {
  const cm = getCM(view), state = cm?.state.vim
  post({vimMode: state ? (state.insertMode ? "insert" : state.visualMode ? "visual" : "normal") : null})
  cm?.on("vim-mode-change", ({mode}) => {
    post({vimMode: mode})
    if (mode === "normal") dismissSignature()
  })
}
// Drops the closed texts. The one on screen must be in `open`.
window.keepEditors = open => { for (const id of buffers.keys()) if (!open.includes(id)) buffers.delete(id) }
// After the file got another name.
window.setEditorLanguage = (id, language) => {
  const target = buffers.get(id), change = {effects: syntax.reconfigure(highlighting(language))}
  if (target === buffer) view.dispatch(change)
  else if (target) target.state = target.state.update(change).state
}
window.undoEditor = () => undo(view)
window.redoEditor = () => redo(view)

// All text comes through structured WebKit arguments. Never interpret source
// or program values as HTML.
const debugMode = new Compartment()
// Render the preview outside the scroller so it is usable at the viewport edges.
const preview = document.createElement("div")
preview.className = "debug-preview"
preview.setAttribute("role", "tooltip")
function showPreview(event) {
  const cell = event.currentTarget
  preview.textContent = cell.dataset.preview
  document.body.append(preview)
  const box = cell.getBoundingClientRect()
  preview.style.left = Math.max(4, Math.min(box.left, innerWidth - preview.offsetWidth - 4)) + "px"
  preview.style.top = (box.bottom + preview.offsetHeight + 4 < innerHeight
    ? box.bottom : Math.max(4, box.top - preview.offsetHeight)) + "px"
}
function cell(text, details, style) {
  const item = document.createElement("span")
  item.textContent = text
  item.dataset.preview = details
  item.className = style
  item.addEventListener("mouseenter", showPreview)
  item.addEventListener("mouseleave", event => {
    if (event.relatedTarget !== preview) preview.remove()
  })
  return item
}
preview.addEventListener("mouseleave", () => preview.remove())

const MAX_NAME_COLUMN = 24
const MAX_VALUE_COLUMN = 40
function columnWidth(length, limit) {
  return (length > limit ? limit : length + 0.5) + "ch"
}

class InlineValue extends WidgetType {
  constructor(rows, columns) {
    super()
    this.columns = columns
    this.rows = rows
  }
  toDOM() {
    const span = document.createElement("span")
    span.className = "debug-value"
    span.style.left = (this.columns.code + 2) + "ch"
    span.style.setProperty("--name-width", columnWidth(this.columns.name, MAX_NAME_COLUMN))
    for (const {name, details, values} of this.rows) {
      span.append(cell(name, details, "binding"))
      // Keep the latest result in the same column even as history fills in.
      values.slice().reverse().forEach((value, i) => {
        const item = cell(value, value, i ? "past" : "current")
        const width = this.columns.values[i]
        if (width) item.style.inlineSize = columnWidth(width, MAX_VALUE_COLUMN)
        span.append(item)
      })
    }
    return span
  }
  destroy() { preview.remove() }
}
window.debugEditor = ({locked = false, range, blocks = [], breakpoints = []}) => {
  if (!view) return
  preview.remove()
  const marks = [], doc = view.state.doc
  if (range && range[1] <= doc.length && range[0] < range[1]) {
    const line = doc.lineAt(range[0])
    marks.push(Decoration.line({class:"debug-next"}).range(line.from))
    marks.push(Decoration.mark({class:"debug-range"}).range(...range))
  }
  const rows = blocks.filter(({line}) => Number.isInteger(line) && line >= 1 && line <= doc.lines)
  const columns = {code:0, name:0, values:[]}
  const byLine = new Map()
  for (const row of rows) {
    const {line, name, values} = row
    if (!byLine.has(line)) byLine.set(line, [])
    byLine.get(line).push(row)
    columns.code = Math.max(columns.code, countColumn(doc.line(line).text, view.state.tabSize))
    columns.name = Math.max(columns.name, countColumn(name, view.state.tabSize))
    values.slice().reverse().forEach((value, i) => {
      const length = countColumn(String(value), view.state.tabSize)
      columns.values[i] = Math.max(columns.values[i] ?? 0, length)
    })
  }
  for (const [line, group] of byLine) {
    const widget = new InlineValue(group, columns)
    marks.push(Decoration.widget({widget, side:1}).range(doc.line(line).to))
  }
  for (const line of breakpoints) {
    if (line > 0 && line <= doc.lines)
      marks.push(Decoration.line({class:"debug-break"}).range(doc.line(line).from))
  }
  const effects = [debugMode.reconfigure([
    // Locked text stays editable for the browser, which keeps the cursor and the movement keys.
    EditorState.readOnly.of(locked), EditorState.changeFilter.of(() => !locked),
    EditorView.decorations.of(Decoration.set(marks,true))
  ])]
  if (range && range[0] <= doc.length) effects.push(EditorView.scrollIntoView(range[0],{y:"nearest"}))
  view.dispatch({effects})
}

function lspOffset(doc, lineZero, charOffset) {
  if (lineZero >= doc.lines) return doc.length
  const lineNum = Math.max(1, (lineZero | 0) + 1)
  const line = doc.line(lineNum)
  const col = Math.min(Math.max(0, charOffset | 0), line.length)
  return line.from + col
}

function visibleSpan(doc, from, to) {
  if (to > from) return [from, Math.min(to, doc.length)]
  if (from < doc.length) return [from, from + 1]
  if (from > 0) return [from - 1, from]
  return [0, 0]
}

function renderDiagnosticDOM(item) {
  const wrap = document.createElement("div")
  wrap.className = "tm-diag"
  const head = document.createElement("div")
  head.className = "tm-diag-head"
  if (item.code) {
    const code = document.createElement("span")
    code.className = "tm-diag-code"
    code.textContent = "[" + item.code + "] "
    head.append(code)
  }
  const msg = document.createElement("span")
  msg.textContent = item.message || ""
  head.append(msg)
  wrap.append(head)
  const related = Array.isArray(item.related) ? item.related : []
  for (const rel of related) {
    const row = document.createElement("div")
    row.className = "tm-diag-rel"
    const loc = rel.inSameFile
      ? (Number.isInteger(rel.line) ? " (line " + rel.line + ")" : "")
      : (rel.fileName && Number.isInteger(rel.line) ? " (" + rel.fileName + ":" + rel.line + ")" : "")
    row.textContent = "↳ " + (rel.message || "") + loc
    wrap.append(row)
  }
  return wrap
}

let lastDiagnosticItems = []
const severities = {2: "warning", 3: "info", 4: "hint"}
const severity = item => severities[item.severity] ?? "error"
const tagClasses = {1: "tm-unnecessary", 2: "tm-deprecated"}

window.setEditorDiagnostics = (items) => {
  if (!view) return
  const doc = view.state.doc
  const list = Array.isArray(items) ? items : []
  lastDiagnosticItems = list
  if (list.length === 0) dismissErrorTooltip()
  const cmDiags = []
  for (const item of list) {
    const rawFrom = lspOffset(doc, item.startLine, item.startChar)
    const rawTo = lspOffset(doc, item.endLine, item.endChar)
    const [from, to] = visibleSpan(doc, rawFrom, rawTo)
    const plain = (item.code ? "[" + item.code + "] " : "") + (item.message || "")
    cmDiags.push({
      from,
      to,
      severity: severity(item),
      markClass: (item.tags ?? []).map(tag => tagClasses[tag]).join(" "),
      message: plain,
      renderMessage: () => renderDiagnosticDOM(item)
    })
    const related = Array.isArray(item.related) ? item.related : []
    for (const rel of related) {
      if (!rel.inSameFile || !Number.isInteger(rel.startLine)) continue
      const rFrom = lspOffset(doc, rel.startLine, rel.startChar)
      const rTo = lspOffset(doc, rel.endLine, rel.endChar)
      const [sFrom, sTo] = visibleSpan(doc, rFrom, rTo)
      cmDiags.push({
        from: sFrom,
        to: sTo,
        severity: "info",
        message: rel.message || "related location"
      })
    }
  }
  view.dispatch(setDiagnostics(view.state, cmDiags))
}

// The style sheet shows the keys at the bottom of both error tips.
window.setErrorTipKeys = keys => {
  const style = document.documentElement.style
  if (keys) style.setProperty("--tm-error-keys", JSON.stringify(keys))
  else style.removeProperty("--tm-error-keys")
}

window.jumpToEditorDiagnostic = next => {
  if (!view) return
  const found = {error: [], warning: []}
  forEachDiagnostic(view.state, (diag, from) => found[diag.severity]?.push(from))
  const positions = found.error.length ? found.error : found.warning
  if (positions.length === 0) return
  positions.sort((a, b) => a - b)
  const head = view.state.selection.main.head
  const raw = next ? positions.find(pos => pos > head) ?? positions[0]
    : positions.findLast(pos => pos < head) ?? positions.at(-1)
  const pos = Math.min(Math.max(0, raw), view.state.doc.length)
  view.dispatch({
    selection: {anchor: pos},
    effects: EditorView.scrollIntoView(pos, {y: "center"})
  })
  view.focus()
  showErrorTooltip()
}

const LSP_KIND_TYPES = {
  2: "method", 3: "function", 4: "function", 5: "property", 6: "variable",
  7: "class", 8: "interface", 9: "namespace", 10: "property", 13: "enum",
  14: "keyword", 15: "text", 20: "constant", 21: "constant", 22: "type", 25: "type"
}
let nextCompletionId = 1
const pendingCompletions = new Map()

window.resolveEditorCompletion = (id, items, isIncomplete) => {
  const resolve = pendingCompletions.get(id)
  if (!resolve) return
  pendingCompletions.delete(id)
  resolve(Array.isArray(items) ? items : [], isIncomplete)
}

// The characters after which the editor asks by itself, or null for Tinfold's.
let triggers = null
window.setEditorTriggers = characters => { triggers = characters }

function endsWithTrigger(before) {
  if (!triggers) return /[.@]$/.test(before) || /^\s*import\s+[^"]*"([^"]*\/)?$/.test(before)
  const last = before.at(-1)
  if (!last || !triggers.completion.includes(last)) return false
  // These begin or continue a path, so elsewhere they don't count.
  return !/["'\/]/.test(last) || [`"`, "'"].some(quote => before.split(quote).length % 2 === 0)
}

function canAutoCompleteBefore(before) {
  return endsWithTrigger(before) || /^\s*import\s+[^"]*"[^"]*$/.test(before) || /[A-Za-z_]\d*$/.test(before)
}

function shouldTriggerCompletion(context) {
  if (context.explicit) return true
  const line = context.state.doc.lineAt(context.pos)
  return canAutoCompleteBefore(line.text.slice(0, context.pos - line.from))
}

function shouldAutoTriggerOnChange(update) {
  let inserted = false
  update.changes.iterChanges((_fromA, _toA, _fromB, _toB, text) => {
    if (text.length > 0 && text.length <= 2) inserted = true
  })
  if (!inserted) return false
  const pos = update.state.selection.main.head
  const line = update.state.doc.lineAt(pos)
  return endsWithTrigger(line.text.slice(0, pos - line.from))
}

function lspCompletionSource(context) {
  if (!window.webkit?.messageHandlers?.editor) return null
  if (context.state.readOnly || !shouldTriggerCompletion(context)) return null
  const doc = context.state.doc
  const lineObj = doc.lineAt(context.pos)
  const line = lineObj.number - 1
  const character = context.pos - lineObj.from
  const before = lineObj.text.slice(0, character)
  const inImport = /^\s*import\s+[^"]*"[^"]*$/.test(before)
  const id = nextCompletionId++
  return new Promise(resolve => {
    const finish = (rawItems, isIncomplete) => {
      if (context.aborted || !rawItems.length) { resolve(null); return }
      const word = context.matchBefore(/@?[A-Za-z_]\w*/)
      const importMatch = context.matchBefore(/[^"]*$/)
      let from = inImport
        ? (importMatch ? importMatch.from : context.pos)
        : (word ? word.from : context.pos)
      const first = rawItems[0]
      if (Number.isInteger(first.startLine) && Number.isInteger(first.startChar)) {
        from = lspOffset(doc, first.startLine, first.startChar)
      }
      const options = rawItems.map(item => {
        const opt = {
          label: item.filterText || item.label,
          displayLabel: item.label.trim(),
          sortText: item.sortText,
          type: LSP_KIND_TYPES[item.kind] || "text",
          detail: item.detail || undefined
        }
        const hasRange = Number.isInteger(item.startLine) && Number.isInteger(item.startChar)
          && Number.isInteger(item.endLine) && Number.isInteger(item.endChar)
        if (hasRange || item.furtherEdits) {
          // The reader can type more before the choice, but what follows the cursor stays.
          const rest = hasRange ? Math.max(0, lspOffset(doc, item.endLine, item.endChar) - context.pos) : 0
          opt.apply = (view, _completion, wordFrom, wordTo) => {
            const {state} = view
            const start = hasRange ? lspOffset(state.doc, item.startLine, item.startChar) : wordFrom
            const end = wordTo + rest
            // One step to undo, also with a new import.
            const changes = state.changes([
              {from: start, to: end, insert: item.insertText ?? item.label},
              ...lspChanges(state.doc, item.furtherEdits ?? [])
            ])
            view.dispatch({changes, selection: {anchor: changes.mapPos(end, 1)}})
          }
        } else if (item.insertText && item.insertText !== opt.label) {
          opt.apply = item.insertText
        }
        return opt
      })
      // Further edits have places in this version of the text, so another letter needs another answer.
      const isForThisText = isIncomplete || rawItems.some(item => item.furtherEdits)
      const validFor = isForThisText ? undefined : inImport ? /^[^"]*$/ : /^@?[A-Za-z_]\w*$/
      resolve({from, options, filter: true, validFor})
    }
    pendingCompletions.set(id, finish)
    context.addEventListener("abort", () => {
      if (pendingCompletions.delete(id)) resolve(null)
    }, {onDocChange: true})  // The host drops the question at each edit, so ask again.
    const trigger = endsWithTrigger(before) ? before.at(-1) : null
    post({complete: {id, version: buffer.version, line, character, trigger}})
  })
}

window.triggerEditorCompletion = () => {
  if (!view) return
  view.focus()
  startCompletion(view)
}

let nextHoverId = 1
// The host answers only the last question.
let pendingHover = null

window.resolveEditorHover = (id, info) => {
  if (pendingHover?.id !== id) return
  const {resolve} = pendingHover
  pendingHover = null
  resolve(info && typeof info === "object" && info.contents ? info : null)
}

function requestLspHover(doc, pos) {
  if (!window.webkit?.messageHandlers?.editor) return Promise.resolve(null)
  const clamped = Math.min(Math.max(0, pos), doc.length)
  const lineObj = doc.lineAt(clamped)
  const line = lineObj.number - 1
  const character = clamped - lineObj.from
  const id = nextHoverId++
  return new Promise(resolve => {
    pendingHover?.resolve(null)
    pendingHover = {id, resolve}
    post({hover: {id, version: buffer?.version, line, character}})
  })
}

function appendInlineMarkdown(container, text) {
  const re = /(`[^`]+`|\*\*[^*]+\*\*|\*[^*]+\*)/g
  let last = 0, match
  while ((match = re.exec(text)) !== null) {
    if (match.index > last) container.append(text.slice(last, match.index))
    const tok = match[0]
    if (tok.startsWith("`")) {
      const el = document.createElement("code")
      el.textContent = tok.slice(1, -1)
      container.append(el)
    } else if (tok.startsWith("**")) {
      const el = document.createElement("strong")
      el.textContent = tok.slice(2, -2)
      container.append(el)
    } else {
      const el = document.createElement("em")
      el.textContent = tok.slice(1, -1)
      container.append(el)
    }
    last = re.lastIndex
  }
  if (last < text.length) container.append(text.slice(last))
}

function renderHoverDOM(contents) {
  const wrap = document.createElement("div")
  wrap.className = "tm-hover"
  const parts = String(contents).split(/```[a-zA-Z0-9_-]*\n?([\s\S]*?)```/g)
  let firstCode = true
  parts.forEach((part, idx) => {
    const trimmed = part.trim()
    if (!trimmed) return
    if (idx % 2 === 1) {
      const pre = document.createElement("pre")
      pre.className = firstCode ? "tm-hover-code" : "tm-hover-example"
      firstCode = false
      pre.textContent = trimmed
      wrap.append(pre)
    } else {
      let list = null
      for (const rawLine of trimmed.split("\n")) {
        const line = rawLine.trim()
        if (!line) { list = null; continue }
        if (/^-{3,}$/.test(line)) {
          list = null
          const hr = document.createElement("hr")
          hr.className = "tm-hover-rule"
          wrap.append(hr)
          continue
        }
        const heading = line.match(/^#{1,3}\s+(.+)$/)
        if (heading) {
          list = null
          const h = document.createElement("div")
          h.className = "tm-hover-heading"
          appendInlineMarkdown(h, heading[1])
          wrap.append(h)
          continue
        }
        const bullet = line.match(/^[-*]\s+(.+)$/)
        if (bullet) {
          if (!list) {
            list = document.createElement("ul")
            list.className = "tm-hover-list"
            wrap.append(list)
          }
          const li = document.createElement("li")
          appendInlineMarkdown(li, bullet[1])
          list.append(li)
          continue
        }
        list = null
        const row = document.createElement("div")
        row.className = "tm-hover-meta"
        appendInlineMarkdown(row, line)
        wrap.append(row)
      }
    }
  })
  return wrap
}

async function lspHoverTooltip(cmView, pos) {
  const doc = cmView.state.doc
  const info = await requestLspHover(doc, pos)
  if (!info || !info.contents) return null
  const from = Number.isInteger(info.startLine) && Number.isInteger(info.startChar)
    ? lspOffset(doc, info.startLine, info.startChar) : pos
  const end = Number.isInteger(info.endLine) && Number.isInteger(info.endChar)
    ? lspOffset(doc, info.endLine, info.endChar) : pos
  return {pos: from, end, above: true, create: () => ({dom: renderHoverDOM(info.contents)})}
}

let typeInfoNode = null
function dismissTypeInfo() {
  if (!typeInfoNode) return false
  typeInfoNode.remove()
  typeInfoNode = null
  return true
}

let errorTooltipNode = null
function dismissErrorTooltip() {
  if (!errorTooltipNode) return false
  errorTooltipNode.remove()
  errorTooltipNode = null
  return true
}

window.toggleEditorErrorTooltip = () => {
  if (!view) return
  view.focus()
  if (!dismissErrorTooltip()) showErrorTooltip()
}

function showErrorTooltip() {
  dismissErrorTooltip()
  if (!lastDiagnosticItems.length) return
  dismissTypeInfo()
  const doc = view.state.doc
  const pos = view.state.selection.main.head
  const cursorLineZero = doc.lineAt(pos).number - 1
  const onLine = lastDiagnosticItems.filter(item => {
    const s = item.startLine | 0
    const e = Number.isInteger(item.endLine) ? item.endLine : s
    return cursorLineZero >= s && cursorLineZero <= e
  })
  const shown = onLine.length ? onLine : lastDiagnosticItems.slice(0, 20)
  const coords = view.coordsAtPos(pos)
  if (!coords) return
  const box = document.createElement("div")
  box.className = "tm-diag-floating"
  for (const item of shown) {
    const entry = document.createElement("div")
    entry.className = "cm-diagnostic cm-diagnostic-" + severity(item)
    if (!onLine.length && Number.isInteger(item.startLine)) {
      const loc = document.createElement("div")
      loc.className = "tm-diag-loc"
      loc.textContent = "line " + (item.startLine + 1)
      entry.append(loc)
    }
    entry.append(renderDiagnosticDOM(item))
    box.append(entry)
  }
  if (!box.isConnected) document.body.append(box)
  const left = Math.max(8, Math.min(coords.left, innerWidth - box.offsetWidth - 8))
  const top = coords.bottom + box.offsetHeight + 8 < innerHeight
    ? coords.bottom + 6
    : Math.max(8, coords.top - box.offsetHeight - 6)
  box.style.left = left + "px"
  box.style.top = top + "px"
  errorTooltipNode = box
}

window.findEditorSource = definition => {
  if (!view) return
  view.focus()
  dismissTypeInfo()
  const {doc, selection: {main: {head}}} = view.state
  const line = doc.lineAt(head)
  post({source: {version: buffer?.version, line: line.number - 1, character: head - line.from, definition}})
}
window.showNoSource = definition => {
  dismissTypeInfo()
  showTypeInfo(definition ? "No definition here."
    : "No source here. Put the cursor on the name of a function, type or import.")
}
window.showEditorNotice = text => {
  if (!view) return
  dismissTypeInfo()
  showTypeInfo(text)
}
// `height` is how far below the top of the editor the line should be. Without one, the editor scrolls only if it must.
window.moveEditorCursor = (line, character, height = null) => {
  const anchor = lspOffset(view.state.doc, line, character)
  // This editor can be smaller than the one where the line was.
  const top = Math.min(height, Math.max(0, view.scrollDOM.clientHeight - 2 * view.defaultLineHeight))
  const effects = EditorView.scrollIntoView(
    anchor, height === null ? {y: "nearest", yMargin: 60} : {y: "start", yMargin: top})
  view.dispatch({selection: {anchor}, effects})
  // Scroll before the next frame, which would show the old place.
  view.coordsAtPos(anchor)
  view.focus()
}
function goToClick(event, view) {
  if (!event.metaKey || event.button) return false
  const anchor = view.posAtCoords({x: event.clientX, y: event.clientY})
  if (anchor === null) return false
  view.dispatch({selection: {anchor}})
  window.findEditorSource(true)
  return true
}

// `VimCheatSheet.swift` lists these.
window.triggerEditorExpressionFunctions = () => {
  dismissTypeInfo()
  dismissSignature()
  dismissErrorTooltip()
  showFunctions(view, buffer?.version, post, showAtCursor, "expression")
}
window.triggerEditorTypeFunctions = () => {
  dismissTypeInfo()
  dismissSignature()
  dismissErrorTooltip()
  showFunctions(view, buffer?.version, post, showAtCursor, "type")
}
const languageCommands = {
  gh: () => queueMicrotask(() => window.triggerEditorExpressionFunctions()),
  gd: () => window.findEditorSource(true),
  gD: () => window.findEditorSource(false),
  K: () => window.triggerEditorTypeInfo(),
  gl: () => window.toggleEditorErrorTooltip(),
  "]d": () => window.jumpToEditorDiagnostic(true),
  "[d": () => window.jumpToEditorDiagnostic(false)
}
for (const [keys, run] of Object.entries(languageCommands)) {
  Vim.defineAction(keys, run)
  Vim.mapCommand(keys, "action", keys, {}, {context: "normal"})
}

// Handle host history before Vim consumes Ctrl-O and Ctrl-I for its own jump list.
const historyKeys = Prec.highest(EditorView.domEventHandlers({
  keydown(event, view) {
    if (!event.ctrlKey || event.metaKey || event.altKey) return false
    const state = getCM(view)?.state.vim
    if (!state || state.insertMode || state.visualMode || state.inputState.keyBuffer.length) return false
    const back = !event.shiftKey && (event.key === "o" || event.key === "-")
    const forward = event.key === "_" || (event.shiftKey ? event.key === "-" : event.key === "i")
    if (!back && !forward) return false
    post({go: back ? -1 : 1})
    return true
  }
}))

const mappedHostVim = new Set()
const hostNormalVim = {
  typeDefinition: "gy",
  typeFunctions: "gH",
  references: "gr",
  fileSymbols: "gs",
  workspaceSymbols: "gS",
  quickOpen: "gp",
  nextTab: "gt",
  previousTab: "gT",
  quickFix: "ga",
  renameSymbol: "gR",
  nextGitChange: "]c",
  previousGitChange: "[c",
}
function checkSimpleEx(name, params) {
  if (params?.bang) { post({vimRejected: `:${name}! isn't supported.`}); return false }
  if (params?.line !== undefined || params?.lineEnd !== undefined) {
    post({vimRejected: `Ranges aren't supported for :${name}.`}); return false
  }
  if (params?.argString && params.argString.trim().length > 0) {
    post({vimRejected: `Arguments aren't supported for :${name}.`}); return false
  }
  return true
}
function mapHostVimCommands(commands) {
  const wanted = new Set(commands)
  for (const [command, keys] of Object.entries(hostNormalVim)) {
    if (!wanted.has(command) || mappedHostVim.has(command)) continue
    mappedHostVim.add(command)
    const action = `host_${command}`
    Vim.defineAction(action, () => post({vimCommand: command}))
    Vim.mapCommand(keys, "action", action, {}, {context: "normal"})
  }
  if (wanted.has("save") && !mappedHostVim.has("save")) {
    mappedHostVim.add("save")
    Vim.defineEx("write", "w", (_cm, params) => {
      if (checkSimpleEx("w", params)) post({vimCommand: "save"})
    })
  }
  if (wanted.has("closeTab") && !mappedHostVim.has("closeTab")) {
    mappedHostVim.add("closeTab")
    Vim.defineEx("quit", "q", (_cm, params) => {
      if (checkSimpleEx("q", params)) post({vimCommand: "closeTab"})
    })
  }
  if (wanted.has("saveAndClose") && !mappedHostVim.has("saveAndClose")) {
    mappedHostVim.add("saveAndClose")
    Vim.defineEx("wq", "wq", (_cm, params) => {
      if (checkSimpleEx("wq", params)) post({vimCommand: "saveAndClose"})
    })
  }
}

// The source popup: the same editor, always locked, with the line numbers of the file.
let firstLine = 0
function readerExtensions(language, useVim) {
  return [
    lineNumbers({formatNumber: n => String(n + firstLine)}), mode.of(useVim ? Prec.high(vim()) : []), basicSetup,
    EditorState.readOnly.of(true), EditorState.changeFilter.of(() => false),
    hoverTooltip(lspHoverTooltip, {hoverTime: 350}), highlighting(language), colors,
    historyKeys, EditorView.domEventHandlers({mousedown: goToClick}),
    EditorView.updateListener.of(update => {
      if (!update.selectionSet) return
      dismissTypeInfo()
      syncReader()
    })
  ]
}
function syncReader() {
  const {state: {doc, selection: {main: {head}}}, scrollDOM} = view, line = doc.lineAt(head)
  // How far below the top of the popup the cursor is, if it is on screen.
  const top = (view.coordsAtPos(head)?.top ?? -1) - scrollDOM.getBoundingClientRect().top
  const height = top >= 0 && top < scrollDOM.clientHeight ? top : null
  post({readerPlace: {line: line.number - 1, character: head - line.from, scroll: scrollDOM.scrollTop, height}})
}
// Escape first ends what is open in the editor, and then closes the popup.
function editorNeedsEscape() {
  const vimState = getCM(view)?.state.vim
  return !!document.querySelector(".cm-search, .cm-vim-panel input")
    || !!(vimState && (vimState.visualMode || vimState.insertMode || vimState.inputState.keyBuffer.length))
}
function closeOnEscape(event) {
  if (event.target.closest(".tm-functions") || event.key !== "Escape" || editorNeedsEscape()) return
  event.preventDefault()
  event.stopPropagation()
  if (!dismissTypeInfo()) post({close: true})
}
// `scroll` is null on the first visit, which shows the cursor.
window.showSourcePage = ({code, language = "tinfold", line, character, scroll, first, vim: useVim, id}) => {
  shown = id
  dismissFunctions()
  dismissTypeInfo()
  if (!view) {
    view = new EditorView({parent: document.body})
    view.scrollDOM.addEventListener("scroll", syncReader)
    window.addEventListener("keydown", closeOnEscape, true)
  }
  const newCode = firstLine !== first || view.state.doc.toString() !== code
  if (newCode) {
    firstLine = first
    view.setState(EditorState.create({doc: code, extensions: readerExtensions(language, useVim)}))
    view.scrollDOM.scrollTop = 0
  }
  const anchor = lspOffset(view.state.doc, line, character)
  view.dispatch({
    selection: {anchor},
    effects: scroll === null ? EditorView.scrollIntoView(anchor, {y: newCode ? "center" : "nearest", yMargin: 60}) : []
  })
  if (scroll !== null) view.scrollDOM.scrollTop = scroll
  view.focus()
}

// The meaning of each name, as a language server knows it. It draws over the colors of the syntax.
const setTokens = StateEffect.define()
const tokenMarks = Prec.highest(StateField.define({
  create: () => Decoration.none,
  update(marks, change) {
    marks = marks.map(change.changes)
    for (const effect of change.effects) if (effect.is(setTokens)) marks = effect.value
    return marks
  },
  provide: field => EditorView.decorations.from(field)
}))
// `editor.html` has a color for each of these. Other kinds keep the color of the syntax.
const tokenStyles = {
  namespace: "name", type: "type", class: "type", struct: "type", enum: "type", interface: "type",
  typeParameter: "type", enumMember: "constant", function: "function", method: "function", macro: "function",
  parameter: "name", variable: "name", property: "name"
}
const styleMarks = Object.fromEntries(
  Object.values(tokenStyles).map(style => [style, Decoration.mark({class: "tm-token-" + style})]))
// `data` has five numbers for each token, as in the protocol for language servers.
function tokenRanges(doc, types, data) {
  const marks = types.map(type => styleMarks[tokenStyles[type]]), ranges = []
  let line = 0, character = 0
  for (let i = 0; i + 4 < data.length; i += 5) {
    if (data[i]) character = 0
    line += data[i]
    character += data[i + 1]
    const from = lspOffset(doc, line, character), to = Math.min(from + data[i + 2], doc.length)
    const mark = marks[data[i + 3]]
    if (mark && from < to) ranges.push(mark.range(from, to))
  }
  return Decoration.set(ranges, true)
}
let hasTokens = false, tokenTimer
function askTokens() {
  clearTimeout(tokenTimer)
  if (hasTokens) post({tokens: {version: buffer.version}})
}
function askTokensSoon() {
  clearTimeout(tokenTimer)
  if (hasTokens) tokenTimer = setTimeout(askTokens, 300)
}
// The host calls this again when the server has news.
window.setEditorTokens = isOn => {
  hasTokens = isOn
  if (isOn) askTokens()
  else view.dispatch({effects: setTokens.of(Decoration.none)})
}
window.resolveEditorTokens = (id, version, types, data) => {
  if (id !== shown || version !== buffer.version) return
  view.dispatch({effects: setTokens.of(tokenRanges(view.state.doc, types, data))})
}

window.triggerEditorTypeInfo = async () => {
  if (!view) return
  view.focus()
  dismissTypeInfo()
  const pos = view.state.selection.main.head, page = shown
  const info = await requestLspHover(view.state.doc, pos)
  // The cursor or the page can change while the server answers.
  if (!info || !info.contents || shown !== page || view.state.selection.main.head !== pos) return
  showTypeInfo(info.contents)
}

function showTypeInfo(contents) { typeInfoNode = showAtCursor(renderHoverDOM(contents)) }

// Above the cursor, if there is room.
function showAtCursor(box, range) {
  const {doc, readOnly, selection} = view.state
  // Read-only excerpts have full-document server coordinates.
  const anchor = range && !readOnly ? lspOffset(doc, range.start.line, range.start.character) : selection.main.from
  const coords = view.coordsAtPos(anchor) ?? view.coordsAtPos(selection.main.head)
  if (!coords) return null
  box.classList.add("tm-hover-floating")
  if (!box.isConnected) document.body.append(box)
  const left = Math.max(8, Math.min(coords.left, innerWidth - box.offsetWidth - 8))
  const top = coords.top - box.offsetHeight - 6 > 8
    ? coords.top - box.offsetHeight - 6
    : Math.min(innerHeight - box.offsetHeight - 8, coords.bottom + 6)
  box.style.left = left + "px"
  box.style.top = top + "px"
  return box
}

// The parameters of a call stay on screen while the reader types them.
let signatureNode = null, signatureId = 0, wantsSignature = false, awaitsSignature = false
function dismissSignature() {
  signatureId++
  awaitsSignature = false
  if (!signatureNode) return false
  signatureNode.remove()
  signatureNode = null
  return true
}
function askSignature() {
  awaitsSignature = true
  const [line, character] = lspPlace(view.state.doc, view.state.selection.main.head)
  post({signature: {id: ++signatureId, version: buffer.version, line, character}})
}
function followSignature(update) {
  if (!update.docChanged && !update.selectionSet || !triggers) return
  let typed = ""
  update.changes.iterChanges((_from, _to, _start, _end, text) => { typed = text.toString() })
  // An editor that closes brackets inserts two characters.
  const isTrigger = typed.length <= 2 && [...typed].some(c => triggers.signature.includes(c))
  // An answer about the text before this change doesn't count.
  if (signatureNode || awaitsSignature || isTrigger) askSignature()
}
window.triggerEditorSignature = () => {
  if (!view) return
  view.focus()
  wantsSignature = true
  askSignature()
}
window.resolveEditorSignature = (id, info) => {
  if (id !== signatureId) return
  dismissSignature()
  const isAnswer = wantsSignature
  wantsSignature = false
  if (!info) {
    if (isAnswer) showTypeInfo("No call here.")
    return
  }
  const box = renderHoverDOM(info.documentation), label = document.createElement("pre")
  const [from, to] = info.parameter ?? [0, 0], active = document.createElement("strong")
  active.textContent = info.label.slice(from, to)
  label.className = "tm-hover-code"
  label.append(info.label.slice(0, from), active, info.label.slice(to))
  box.prepend(label)
  signatureNode = showAtCursor(box)
}
window.pressEditorKey = key => view?.contentDOM.dispatchEvent(
  new KeyboardEvent("keydown", {key, metaKey: true, bubbles: true, cancelable: true}))

window.setEditorGitHunks = (id, hunks, revision) => {
  if (id !== shown || !view || !buffer?.gitEnabled) return
  view.dispatch({effects: setGitHunksEffect.of({hunks: hunks || [], revision: revision || null})})
}
window.setEditorDiffView = (id, diff) => {
  const target = buffers.get(id)
  if (!target || !target.gitEnabled) return
  const effect = diffCompartment.reconfigure(diffExtensionsFor(diff))
  if (target === buffer && view) {
    view.dispatch({effects: effect})
  } else {
    target.state = target.state.update({effects: effect}).state
  }
}
window.jumpToEditorGitChange = next => {
  if (buffer?.gitEnabled) jumpToGitChange(view, next)
}
window.toggleEditorInlineDiff = () => {
  if (buffer?.gitEnabled) toggleInlineDiffAtCursor(view)
}

document.addEventListener("pointerdown", event => {
  if (typeInfoNode && !typeInfoNode.contains(event.target)) dismissTypeInfo()
  if (signatureNode && !signatureNode.contains(event.target)) dismissSignature()
  if (errorTooltipNode && !errorTooltipNode.contains(event.target)) dismissErrorTooltip()
}, true)
window.addEventListener("blur", () => {
  dismissFunctions()
  dismissTypeInfo()
  dismissSignature()
  dismissErrorTooltip()
})
