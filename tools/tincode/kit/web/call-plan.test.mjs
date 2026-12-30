import assert from "node:assert/strict"
import test from "node:test"
import {EditorState} from "@codemirror/state"
import {history, undo, redo} from "@codemirror/commands"
import {activeHoles, stepHole, wrap} from "./call-plan.mjs"

const literal = 'b"${1:x}#{x}🦉"'
const original = "fun main() {\n  " + literal + ";\n}"
const range = {start: {line: 1, character: 2}, end: {line: 1, character: 2 + literal.length}}
const zero = {line: 0, character: 0}
const item = {
  importEdit: {range: {start: zero, end: zero}, newText: 'import m "m"\n\n'},
  callPlan: {parts: [{text: "m.take("}, {expression: true, borrow: "ref"}, {text: ", "},
    {hole: "other"}, {text: ")"}]}
}

function editor() {
  const view = {state: EditorState.create({doc: original, extensions: [history(), activeHoles]})}
  view.dispatch = change => { view.state = change.state ?? view.state.update(change).state }
  return view
}

test("literal and import form a single isolated undo step", () => {
  const view = editor()
  view.dispatch(wrap(view.state, range, item))
  const wrapped = item.importEdit.newText + original.replace(literal, () => "m.take(&" + literal + ", other)")
  assert.equal(view.state.doc.toString(), wrapped)
  assert.equal(view.state.sliceDoc(view.state.selection.main.from, view.state.selection.main.to), "other")
  assert.ok(undo(view))
  assert.equal(view.state.doc.toString(), original)
  assert.equal(view.state.field(activeHoles), null)
  assert.ok(redo(view))
  assert.equal(view.state.doc.toString(), wrapped)
})

test("exit follows an empty then extended hole", () => {
  const view = editor()
  view.dispatch(wrap(view.state, range, item))
  view.dispatch(view.state.replaceSelection(""))
  const [hole] = view.state.field(activeHoles).holes
  assert.equal(hole.from, hole.to)
  view.dispatch(view.state.replaceSelection("a_much_longer_argument"))
  assert.ok(stepHole(view, 1))
  assert.equal(view.state.selection.main.head, view.state.doc.toString().indexOf(");") + 1)
  assert.equal(view.state.field(activeHoles), null)
})

test("outside edits cancel navigation and invalid plans cannot wrap", () => {
  const view = editor()
  assert.equal(wrap(view.state, range, {callPlan: {parts: []}}), null)
  view.dispatch(wrap(view.state, range, item))
  view.dispatch({changes: {from: 0, insert: "//"}})
  assert.equal(view.state.field(activeHoles), null)
})

test("multi-argument call plan substitutes each expression with its borrow and optional holes", () => {
  const doc = 'fun main() {\n  res := xs, b"${1:a}"\n}'
  const view = {state: EditorState.create({doc, extensions: [history(), activeHoles]})}
  view.dispatch = change => { view.state = change.state ?? view.state.update(change).state }
  const exprRange = {start: {line: 1, character: 9}, end: {line: 1, character: 22}}
  const argRanges = [
    {start: {line: 1, character: 9}, end: {line: 1, character: 11}},
    {start: {line: 1, character: 13}, end: {line: 1, character: 22}},
  ]
  const multiItem = {
    importEdit: {range: {start: zero, end: zero}, newText: 'import vec "std/vec"\n\n'},
    callPlan: {parts: [
      {text: "vec.push("},
      {expression: true, index: 0, borrow: "mutRef"},
      {text: ", "},
      {expression: true, index: 1, borrow: "none"},
      {text: ")"}
    ]}
  }
  const tr = wrap(view.state, exprRange, multiItem, false, argRanges)
  assert.ok(tr)
  view.dispatch(tr)
  assert.equal(view.state.doc.toString(), 'import vec "std/vec"\n\nfun main() {\n  res := vec.push(&!xs, b"${1:a}")\n}')
  assert.equal(view.state.field(activeHoles), null)
  assert.ok(undo(view))
  assert.equal(view.state.doc.toString(), doc)
})

test("multi-argument call plan rejects missing or duplicate argument indices", () => {
  const doc = "fun main() {\n  a, b\n}"
  const state = EditorState.create({doc, extensions: [activeHoles]})
  const exprRange = {start: {line: 1, character: 2}, end: {line: 1, character: 6}}
  const argRanges = [
    {start: {line: 1, character: 2}, end: {line: 1, character: 3}},
    {start: {line: 1, character: 5}, end: {line: 1, character: 6}},
  ]
  const dup = {callPlan: {parts: [
    {text: "f("}, {expression: true, index: 0, borrow: "none"}, {text: ", "},
    {expression: true, index: 0, borrow: "none"}, {text: ")"}
  ]}}
  assert.equal(wrap(state, exprRange, dup, false, argRanges), null)
  const unindexed = {callPlan: {parts: [
    {text: "f("}, {expression: true, borrow: "none"}, {text: ", "},
    {expression: true, borrow: "none"}, {text: ")"}
  ]}}
  assert.equal(wrap(state, exprRange, unindexed, false, argRanges), null)
})

test("multi-argument call plan preserves comments between arguments", () => {
  const doc = "fun main() {\n  a, /* keep this */ b\n}"
  const view = {state: EditorState.create({doc, extensions: [history(), activeHoles]})}
  view.dispatch = change => { view.state = change.state ?? view.state.update(change).state }
  const exprRange = {start: {line: 1, character: 2}, end: {line: 1, character: 22}}
  const argRanges = [
    {start: {line: 1, character: 2}, end: {line: 1, character: 3}},
    {start: {line: 1, character: 21}, end: {line: 1, character: 22}},
  ]
  const plan = {callPlan: {parts: [
    {text: "f("},
    {expression: true, index: 0, borrow: "mutRef"},
    {text: ", "},
    {expression: true, index: 1, borrow: "none"},
    {text: ")"}
  ]}}
  view.dispatch(wrap(view.state, exprRange, plan, false, argRanges))
  assert.equal(view.state.doc.toString(), "fun main() {\n  f(&!a, /* keep this */ b)\n}")
})
