import {closeCompletion} from "@codemirror/autocomplete"
import {getCM, Vim} from "@replit/codemirror-vim"
import {wrap} from "./call-plan.mjs"

const scopes = {all: "All", local: "Local", imported: "Imported", workspace: "Workspace", std: "std"}
let popup, sequence = 0
export function dismissFunctions(focus = false) {
  if (!popup) return
  const p = popup
  popup = null
  clearTimeout(p.timer)
  document.removeEventListener("pointerdown", p.outside, true)
  p.box.remove()
  if (focus) p.view.focus()
}

function element(tag, text = "") {
  const el = document.createElement(tag)
  el.textContent = text
  return el
}

function highlight(row, item) {
  const [start, end] = item.matchParam, sig = item.signature
  // Keep the server's parameter offsets relative to the original signature.
  const prefix = sig.slice(0, start)
  const nameAt = prefix.lastIndexOf(item.name, prefix.search(/[[(]/))
  const code = element("code", item.qualifier && nameAt >= 0
    ? prefix.slice(0, nameAt) + item.qualifier + "." + prefix.slice(nameAt)
    : prefix)
  code.append(element("mark", sig.slice(start, end)), sig.slice(end))
  if (item.consumes) code.append(element("strong", "moves"))
  if (item.matchRole) {
    const label = item.matchRole === "both" ? "arg & returns" : item.matchRole === "return" ? "returns" : "arg"
    code.append(element("strong", label))
  }
  row.append(code)
  if (item.doc) row.append(element("small", item.doc))
}

function select(p, index) {
  const row = p.list.querySelectorAll("button")[index]
  if (!row) return
  p.list.querySelector("[aria-selected=true]")?.setAttribute("aria-selected", "false")
  p.index = index
  row.setAttribute("aria-selected", "true")
  row.scrollIntoView({block: "nearest"})
}

// Rows have variable heights and group headings between them.
function page(p, step) {
  const rows = p.list.querySelectorAll("button")
  const start = rows[p.index]
  if (!start) return
  const distance = p.list.clientHeight - start.offsetHeight
  let i = p.index
  while (rows[i + step]) {
    i += step
    if (Math.abs(rows[i].offsetTop - start.offsetTop) >= distance) break
  }
  select(p, i)
}

function cycleScope(p, step) {
  if (p.scope == null) {
    p.steps = (p.steps ?? 0) + step
    return
  }
  const keys = Object.keys(scopes)
  chooseScope(p, keys[(keys.indexOf(p.scope) + step % keys.length + keys.length) % keys.length])
}

function setScope(p, scope) {
  p.scope = scope
  for (const button of p.tabs.querySelectorAll("button"))
    button.setAttribute("aria-pressed", String(button.dataset.scope === scope))
}

function chooseScope(p, scope) {
  p.input.focus()
  p.post({functionScope: scope})
  if (scope === p.scope) return
  p.accept = null
  setScope(p, scope)
  clearTimeout(p.timer)
  if (!p.pending && p.all && p.all.query === p.input.value) {
    const {info} = p.all
    const items = scope === "all" ? info.items : info.items.filter(item => item.tier === scope)
    render(p, {...info, items, totalMatched: items.length})
    return
  }
  p.list.textContent = "Searching…"
  p.status.textContent = ""
  p.info = null
  request(p)
}

function render(p, info) {
  const selected = p.info?.items[p.index]?.id
  p.info = info
  p.displayed = p.input.value
  p.displayedScope = p.scope
  p.list.replaceChildren()
  p.footer.textContent = !info.items.length ? "Esc Close"
    : p.mode === "type" ? "↑↓ Select　 PgUp/PgDn Page　 ↩ Definition　 ⌥↩ Peek　 Esc Close"
    : "↑↓ Select　 PgUp/PgDn Page　 " + (info.canWrap && !p.view.state.readOnly ? "↩ Wrap　 ⌥↩" : "↩") + " Definition　 Esc Close"
  p.title.textContent = info.type || (p.mode === "type" ? "Functions for Type" : "Functions for Expression")
  p.status.textContent = [info.items.length && info.status === "indexing" && "Indexing…",
    info.truncated && `Showing top ${info.items.length} of ${info.totalMatched}`].filter(Boolean).join(" · ")
  if (!info.items.length) {
    p.list.textContent = info.status === "indexing" ? "Indexing workspace…"
      : info.status === "noType" ? "No type here."
      : info.status === "noExpression" ? "No expression here."
      : p.scope !== "all" ? `No matches in ${scopes[p.scope]}.`
      : p.input.value ? "No matching functions."
      : p.mode === "type" ? `No functions use ${info.type}.` : `No functions take ${info.type}.`
    if (info.status === "noExpression" || info.status === "noType" ||
        (info.status === "complete" && p.scope === "all" && !p.input.value)) {
      p.box.replaceChildren(p.list)
      p.box.style.width = "auto"
      p.view.focus()
      p.timer = setTimeout(() => { if (popup === p) dismissFunctions() }, 1800)
    }
    p.showAtCursor(p.box, info.exprRange)
    return
  }
  let tier
  info.items.forEach((item, i) => {
    if (p.scope === "all" && tier !== item.tier) {
      tier = item.tier
      p.list.append(element("small", scopes[tier]))
    }
    const row = element("button")
    row.tabIndex = -1
    highlight(row, item)
    row.onmousedown = e => e.preventDefault()
    row.onclick = e => { select(p, i); accept(p, e.altKey) }
    p.list.append(row)
  })
  p.showAtCursor(p.box, info.exprRange)
  select(p, Math.max(0, info.items.findIndex(i => i.id === selected)))
}

// Always use the compiler filter, including when backspacing after truncation.
// Coalesce edits while a request is running. Acceptance also goes through this
// queue to recheck the candidate against changes in other files.
function request(p) {
  if (popup !== p || p.pending) return
  clearTimeout(p.timer)
  p.pending = ++sequence
  p.query = p.input.value
  p.requestedScope = p.scope
  p.post({functions: {...p.target, id: p.pending, query: p.query, scope: p.scope}})
}

function accept(p, peek) {
  const item = p.info?.items[p.index]
  if (!item || p.displayed !== p.input.value || p.displayedScope !== p.scope) return
  p.accept = {item, peek: p.mode === "type" ? peek : (peek || p.view.state.readOnly || !p.info.canWrap)}
  request(p)
}

function samePlan(a, b) {
  const left = a.parts, right = b.parts
  return left.length === right.length && left.every((part, i) =>
    ["text", "hole", "expression", "borrow", "index"].every(key => part[key] === right[i][key]))
}

function sameRange(a, b) {
  return a && b && ["start", "end"].every(k =>
    a[k].line === b[k].line && a[k].character === b[k].character)
}

function sameRanges(a, b) {
  if (!a && !b) return true
  return Array.isArray(a) && Array.isArray(b) && a.length === b.length && a.every((r, i) => sameRange(r, b[i]))
}

window.resolveEditorFunctions = (id, info, scope = "all") => {
  const p = popup
  if (!p || id !== p.pending) return
  p.pending = null
  if (p.doc !== p.view.state.doc) return dismissFunctions()
  if (p.scope == null) {
    setScope(p, scope)
    if (p.steps) {
      cycleScope(p, p.steps)
      if (p.pending) return
    }
  }
  if (p.query !== p.input.value || (p.requestedScope ?? scope) !== p.scope) return request(p)
  p.all = null
  if (!info) {
    p.footer.textContent = "Esc Close"
    p.list.textContent = "Functions unavailable."
    p.info = p.accept = null
    return
  }
  const action = p.accept
  p.accept = null
  if (action) {
    const item = info.items.find(i => i.id === action.item.id)
    if (p.mode === "type") {
      if (item && item.signature === action.item.signature && item.module === action.item.module) {
        dismissFunctions(true)
        return p.post({source: {...item.sourceLocator, definition: !action.peek}})
      }
    } else if (item && samePlan(item.callPlan, action.item.callPlan)
        && item.signature === action.item.signature && item.module === action.item.module
        && sameRange(info.exprRange, p.info.exprRange)
        && sameRanges(info.argRanges, p.info.argRanges)) {
      dismissFunctions(true)
      if (action.peek || !info.canWrap) return p.post({source: item.sourceLocator})
      const cm = getCM(p.view), normal = cm && !cm.state.vim.insertMode
      const edit = wrap(p.view.state, info.exprRange, item, normal, info.argRanges)
      if (!edit) return
      if (normal && item.callPlan.parts.some(part => part.hole != null)) Vim.handleKey(cm, "i", "mapping")
      p.view.dispatch(edit)
      return
    }
  }
  if (p.scope === "all" && info.status === "complete" && !info.truncated)
    p.all = {query: p.query, info}
  render(p, info)
  if (info.status === "indexing") p.timer = setTimeout(() => request(p), 150)
}

export function showFunctions(view, version, post, showAtCursor, mode = "expression") {
  dismissFunctions()
  closeCompletion(view)
  const {doc, selection: {main}} = view.state
  function position(offset) {
    const line = doc.lineAt(offset)
    return {line: line.number - 1, character: offset - line.from}
  }
  const target = {...position(main.head), version}
  if (mode === "type") target.kind = "type"
  if (mode !== "type" && !main.empty) target.range = {start: position(main.from), end: position(main.to)}
  const box = element("section"), title = element("strong", mode === "type" ? "Functions for Type" : "Functions for Expression")
  const status = element("small"), input = element("input"), list = element("div", "Searching…")
  input.placeholder = "Filter functions"
  input.setAttribute("aria-label", input.placeholder)
  box.className = "tm-functions"
  const header = element("header")
  header.append(title, input, status)
  const tabs = element("nav")
  tabs.setAttribute("aria-label", "Function scope")
  const footer = element("footer", "Esc Close")
  box.append(header, tabs, list, footer)
  if (!showAtCursor(box)) return
  const p = popup = {box, view, target, doc, post, showAtCursor, input, title, status, tabs, list, footer, scope: null, index: 0, mode}
  for (const [scope, label] of Object.entries(scopes)) {
    const tab = element("button", label)
    tab.dataset.scope = scope
    tab.onmousedown = event => event.preventDefault()
    tab.onclick = () => chooseScope(p, scope)
    tabs.append(tab)
  }
  tabs.append(element("kbd", "Tab / ⇧Tab"))
  p.outside = event => { if (!box.contains(event.target)) dismissFunctions(true) }
  document.addEventListener("pointerdown", p.outside, true)
  input.oninput = () => {
    p.accept = null
    clearTimeout(p.timer)
    p.timer = setTimeout(() => request(p), 60)
  }
  input.onkeydown = event => {
    event.stopPropagation()
    const {key, ctrlKey, altKey} = event
    const down = key === "ArrowDown" || (ctrlKey && key === "n")
    const up = key === "ArrowUp" || (ctrlKey && key === "p")
    if (key === "Tab") cycleScope(p, event.shiftKey ? -1 : 1)
    else if (key === "PageDown" || key === "PageUp") page(p, key === "PageDown" ? 1 : -1)
    else if (up || down) select(p, p.index + (down ? 1 : -1))
    else if (key === "Enter") accept(p, altKey)
    else if (key === "Escape") dismissFunctions(true)
    else return
    event.preventDefault()
  }
  input.focus()
  request(p)
}
