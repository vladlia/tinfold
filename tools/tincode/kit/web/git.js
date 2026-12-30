import {Compartment, EditorState, StateEffect, StateField} from "@codemirror/state"
import {Decoration, EditorView, GutterMarker, WidgetType, gutter} from "@codemirror/view"
import {unifiedMergeView} from "@codemirror/merge"

export const setGitHunksEffect = StateEffect.define()
export const toggleInlineHunkEffect = StateEffect.define()

class GitBarMarker extends GutterMarker {
  constructor(kind, hunkID) {
    super()
    this.kind = kind
    this.hunkID = hunkID
  }
  eq(other) { return other.kind === this.kind && other.hunkID === this.hunkID }
  toDOM() {
    const el = document.createElement("div")
    el.className = "cm-git-bar cm-git-bar-" + this.kind
    el.dataset.hunkId = this.hunkID
    return el
  }
}

class InlineHunkWidget extends WidgetType {
  constructor(hunk, index, total, revision, post) {
    super()
    this.hunk = hunk
    this.index = index
    this.total = total
    this.revision = revision
    this.post = post
  }
  eq(other) {
    return other.hunk.id === this.hunk.id
      && other.index === this.index
      && other.total === this.total
      && other.revision?.bufferVersion === this.revision?.bufferVersion
      && other.revision?.indexBlobID === this.revision?.indexBlobID
  }
  toDOM(view) {
    const box = document.createElement("div")
    box.className = "tm-git-inline"
    box.addEventListener("mousedown", e => e.stopPropagation())

    const header = document.createElement("div")
    header.className = "tm-git-inline-header"
    const label = document.createElement("span")
    label.className = "tm-git-inline-title"
    label.textContent = `Change ${this.index + 1} of ${this.total} (${this.hunk.kind})`
    header.append(label)

    const actions = document.createElement("div")
    actions.className = "tm-git-inline-actions"
    const btn = (text, onClick) => {
      const b = document.createElement("button")
      b.type = "button"
      b.textContent = text
      b.onclick = e => { e.preventDefault(); e.stopPropagation(); onClick() }
      return b
    }
    actions.append(
      btn("Prev", () => jumpToGitChange(view, false, true)),
      btn("Next", () => jumpToGitChange(view, true, true)),
      btn("Stage Hunk", () => {
        if (this.revision) {
          this.post({gitAction: {action: "stageHunk", hunkID: this.hunk.id, revision: this.revision}})
        }
      }),
      btn("Revert Hunk", () => revertHunk(view, this.hunk)),
      btn("Full Diff", () => this.post({gitAction: {action: "fullDiff"}})),
      btn("Close", () => view.dispatch({effects: toggleInlineHunkEffect.of(null)}))
    )
    header.append(actions)
    box.append(header)

    const body = document.createElement("pre")
    body.className = "tm-git-inline-body"
    if (this.hunk.oldLines.length) {
      // Render strictly as plain text (never HTML).
      body.textContent = this.hunk.oldLines.map(l => "- " + l).join("\n")
    } else {
      body.textContent = "(Added lines — no original lines in index)"
    }
    box.append(body)
    return box
  }
  ignoreEvent() { return true }
}

export const gitStateField = StateField.define({
  create() {
    return {hunks: [], revision: null, openHunkID: null, stale: false}
  },
  update(value, tr) {
    let next = value
    if (tr.docChanged) {
      next = {...next, openHunkID: null, stale: true}
    }
    for (const e of tr.effects) {
      if (e.is(setGitHunksEffect)) {
        const {hunks, revision} = e.value
        const stillOpen = next.openHunkID && hunks.some(h => h.id === next.openHunkID) ? next.openHunkID : null
        next = {hunks, revision, openHunkID: stillOpen, stale: false}
      } else if (e.is(toggleInlineHunkEffect)) {
        next = {...next, openHunkID: next.stale ? null : e.value}
      }
    }
    return next
  }
})

function findHunkForLine(hunks, lineNumber) {
  for (let i = 0; i < hunks.length; i++) {
    const h = hunks[i]
    const start = Math.max(1, h.newStart)
    const end = h.newCount > 0 ? start + h.newCount - 1 : start
    if (lineNumber >= start && lineNumber <= end) return {hunk: h, index: i}
  }
  return null
}

export function revertHunk(view, hunk) {
  if (!view || view.state.readOnly) return false
  const st = view.state.field(gitStateField, false)
  if (!st || st.stale) return false
  const doc = view.state.doc
  const totalLines = doc.lines
  const oldText = hunk.oldLines.join("\n")

  if (hunk.kind === "added") {
    const fromLine = Math.min(Math.max(1, hunk.newStart), totalLines)
    const toLine = Math.min(fromLine + hunk.newCount - 1, totalLines)
    let from = doc.line(fromLine).from
    let to = doc.line(toLine).to
    if (to < doc.length) {
      to += 1
    } else if (from > 0) {
      from -= 1
    }
    view.dispatch({changes: {from, to, insert: ""}, effects: toggleInlineHunkEffect.of(null)})
    return true
  }

  if (hunk.kind === "deleted") {
    const anchor = hunk.newStart
    if (anchor <= 0) {
      const insert = doc.length > 0 ? oldText + "\n" : oldText
      view.dispatch({changes: {from: 0, to: 0, insert}, effects: toggleInlineHunkEffect.of(null)})
    } else {
      const ln = doc.line(Math.min(anchor, totalLines))
      const insert = "\n" + oldText
      view.dispatch({changes: {from: ln.to, to: ln.to, insert}, effects: toggleInlineHunkEffect.of(null)})
    }
    return true
  }

  // Modified hunk: replace lines [newStart .. newStart + newCount - 1] with oldLines.
  const fromLine = Math.min(Math.max(1, hunk.newStart), totalLines)
  const toLine = Math.min(fromLine + Math.max(1, hunk.newCount) - 1, totalLines)
  const from = doc.line(fromLine).from
  const to = doc.line(toLine).to
  view.dispatch({changes: {from, to, insert: oldText}, effects: toggleInlineHunkEffect.of(null)})
  return true
}

export function jumpToGitChange(view, next, keepWidgetOpen = false) {
  if (!view) return false
  const st = view.state.field(gitStateField, false)
  if (!st || !st.hunks.length) return false
  const currentLine = view.state.doc.lineAt(view.state.selection.main.head).number
  const hunks = st.hunks
  let chosen = null
  if (next) {
    chosen = hunks.find(h => Math.max(1, h.newStart) > currentLine) ?? hunks[0]
  } else {
    for (let i = hunks.length - 1; i >= 0; i--) {
      if (Math.max(1, hunks[i].newStart) < currentLine) { chosen = hunks[i]; break }
    }
    chosen ??= hunks[hunks.length - 1]
  }
  const line = Math.min(Math.max(1, chosen.newStart), view.state.doc.lines)
  const pos = view.state.doc.line(line).from
  const effects = [EditorView.scrollIntoView(pos, {y: "center"})]
  if (keepWidgetOpen || st.openHunkID) effects.push(toggleInlineHunkEffect.of(chosen.id))
  view.dispatch({selection: {anchor: pos}, effects})
  view.focus()
  return true
}

export function toggleInlineDiffAtCursor(view) {
  if (!view) return false
  const st = view.state.field(gitStateField, false)
  if (!st || !st.hunks.length) return false
  const line = view.state.doc.lineAt(view.state.selection.main.head).number
  const found = findHunkForLine(st.hunks, line)
  if (!found) {
    if (st.openHunkID) {
      view.dispatch({effects: toggleInlineHunkEffect.of(null)})
      return true
    }
    return false
  }
  const nextID = st.openHunkID === found.hunk.id ? null : found.hunk.id
  view.dispatch({effects: toggleInlineHunkEffect.of(nextID)})
  return true
}

export function dismissInlineGitDiff(view) {
  if (!view) return false
  const st = view.state.field(gitStateField, false)
  if (!st || !st.openHunkID) return false
  view.dispatch({effects: toggleInlineHunkEffect.of(null)})
  return true
}

export const diffCompartment = new Compartment()

export function diffExtensionsFor(diff) {
  if (!diff || typeof diff.baseText !== "string") return []
  const exts = [
    unifiedMergeView({
      original: diff.baseText,
      mergeControls: false,
      highlightChanges: true,
      gutter: true
    })
  ]
  if (diff.readOnly) {
    exts.push(EditorState.readOnly.of(true), EditorState.changeFilter.of(() => false))
  }
  return exts
}

export function createGitExtensions(post) {
  const gitGutter = gutter({
    class: "cm-git-gutter",
    lineMarker(view, line) {
      const st = view.state.field(gitStateField, false)
      if (!st || !st.hunks.length) return null
      const lineNumber = view.state.doc.lineAt(line.from).number
      const found = findHunkForLine(st.hunks, lineNumber)
      return found ? new GitBarMarker(found.hunk.kind, found.hunk.id) : null
    },
    lineMarkerChange(update) {
      return update.transactions.some(tr => tr.effects.some(e => e.is(setGitHunksEffect)))
    },
    domEventHandlers: {
      mousedown(view, line) {
        const st = view.state.field(gitStateField, false)
        if (!st || !st.hunks.length) return false
        const lineNumber = view.state.doc.lineAt(line.from).number
        const found = findHunkForLine(st.hunks, lineNumber)
        if (!found) return false
        const nextID = st.openHunkID === found.hunk.id ? null : found.hunk.id
        view.dispatch({effects: toggleInlineHunkEffect.of(nextID)})
        return true
      }
    }
  })

  const inlineField = StateField.define({
    create() { return Decoration.none },
    update(value, tr) {
      const st = tr.state.field(gitStateField, false)
      if (!st || !st.openHunkID) return Decoration.none
      const idx = st.hunks.findIndex(h => h.id === st.openHunkID)
      if (idx < 0) return Decoration.none
      const hunk = st.hunks[idx]
      const lineNum = Math.min(Math.max(1, hunk.newStart + Math.max(0, hunk.newCount - 1)), tr.state.doc.lines)
      const lineEnd = tr.state.doc.line(lineNum).to
      return Decoration.set([
        Decoration.widget({
          widget: new InlineHunkWidget(hunk, idx, st.hunks.length, st.revision, post),
          block: true,
          side: 1
        }).range(lineEnd)
      ])
    },
    provide: f => EditorView.decorations.from(f)
  })

  return [
    gitStateField,
    gitGutter,
    diffCompartment.of([]),
    inlineField
  ]
}
