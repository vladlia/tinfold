import {Prec, StateEffect, StateField} from "@codemirror/state"
import {EditorView} from "@codemirror/view"
import {isolateHistory} from "@codemirror/commands"
import {acceptCompletion, closeCompletion, completionStatus} from "@codemirror/autocomplete"

const session = StateEffect.define()
export const activeHoles = StateField.define({
  create: () => null,
  update(value, tr) {
    for (const effect of tr.effects) if (effect.is(session)) return effect.value
    if (!value || !tr.docChanged) return value
    if (tr.isUserEvent("undo") || tr.isUserEvent("redo")) return null
    let outside = false
    tr.changes.iterChangedRanges((a, b) => {
      if (!value.holes.some(h => h.from <= a && b <= h.to)) outside = true
    })
    if (outside) return null
    const holes = value.holes.map(h => ({
      from: tr.changes.mapPos(h.from, -1), to: tr.changes.mapPos(h.to, 1)
    }))
    return {...value, holes, exit: tr.changes.mapPos(value.exit, 1)}
  }
})

export function clearHoles(view) {
  if (view?.state.field(activeHoles, false)) view.dispatch({effects: session.of(null)})
}

function select(hole) { return {anchor: hole.from, head: hole.to} }

export function stepHole(view, delta) {
  const current = view.state.field(activeHoles)
  if (!current) return false
  if (completionStatus(view.state)) return acceptCompletion(view)
  const index = Math.max(0, current.index + delta), hole = current.holes[index]
  view.dispatch({
    effects: session.of(hole ? {...current, index} : null),
    selection: hole ? select(hole) : {anchor: current.exit}, scrollIntoView: true
  })
  return true
}

// A high-priority keymap would move all CodeMirror shortcuts ahead of Vim.
export const holeKeys = Prec.highest(EditorView.domEventHandlers({
  keydown(event, view) {
    if (!view.state.field(activeHoles) || event.metaKey || event.ctrlKey || event.altKey) return false
    if (event.key === "Tab") return stepHole(view, event.shiftKey ? -1 : 1)
    if (event.key === "Escape") {
      if (closeCompletion(view)) return true
      clearHoles(view)
    }
    return false
  }
}))

function offset(doc, pos) {
  if (!pos || pos.line < 0 || pos.line >= doc.lines || pos.character < 0) return -1
  const line = doc.line(pos.line + 1)
  return pos.character <= line.length ? line.from + pos.character : -1
}

// All ranges from the server refer to the original document. Only the start of
// the replacement crosses the change set. Holes are relative to the new text.
export function wrap(state, range, item, normal, argRanges = null) {
  const {doc} = state
  const from = offset(doc, range?.start), to = offset(doc, range?.end)
  if (state.readOnly || from < 0 || to <= from) return null
  const parts = item.callPlan.parts
  let insert = "", count = 0
  const holes = [], edits = [], seen = new Set()
  for (let i = 0; i < parts.length; i++) {
    const part = parts[i]
    if (part.expression) {
      count++
      const prefix = {none: "", ref: "&", mutRef: "&!"}[part.borrow]
      if (typeof prefix !== "string") return null
      if (argRanges) {
        if (part.index == null) return null
        const argRange = argRanges[part.index]
        const af = offset(doc, argRange?.start), at = offset(doc, argRange?.end)
        if (af < from || at > to || at <= af || seen.has(part.index)) return null
        seen.add(part.index)
        insert += prefix + doc.sliceString(af, at)
      } else {
        if (part.index != null) return null
        insert += prefix + doc.sliceString(from, to)
      }
    } else if (part.hole != null) {
      holes.push({from: insert.length, to: insert.length + part.hole.length})
      insert += part.hole
    } else if (part.text != null) {
      // Preserve comments between consecutive argument ranges (e.g. `a, /* keep */ b`).
      const prev = parts[i - 1], next = parts[i + 1]
      if (argRanges && part.text === ", " && prev?.expression && next?.expression
          && prev.index != null && next.index === prev.index + 1) {
        const gapFrom = offset(doc, argRanges[prev.index]?.end)
        const gapTo = offset(doc, argRanges[next.index]?.start)
        const gap = gapFrom >= from && gapTo > gapFrom && gapTo <= to ? doc.sliceString(gapFrom, gapTo) : ""
        insert += gap.includes("//") || gap.includes("/*") ? gap : part.text
      } else {
        insert += part.text
      }
    } else return null
  }
  const expected = argRanges ? argRanges.length : 1
  if (count !== expected) return null
  if (item.importEdit) {
    const {range, newText} = item.importEdit
    const at = offset(doc, range.start)
    if (at < 0 || at >= from || at !== offset(doc, range.end)) return null
    edits.push({from: at, insert: newText})
  }
  edits.push({from, to, insert})
  const changes = state.changes(edits), start = changes.mapPos(from, -1), exit = start + insert.length
  for (const h of holes) { h.from += start; h.to += start }
  const anchor = normal && doc.lineAt(to).to === to ? exit - 1 : exit
  return {
    changes, selection: holes.length ? select(holes[0]) : {anchor},
    effects: session.of(holes.length ? {holes, index: 0, exit} : null),
    annotations: isolateHistory.of("full"), scrollIntoView: true
  }
}
