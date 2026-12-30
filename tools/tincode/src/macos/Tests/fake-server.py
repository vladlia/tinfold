"""A language server that follows a script, for tests. The first argument is JSON:

capabilities  replaces entries of the server's capabilities
crash         the method after which the server ends, or "start"
completions   the answer to a completion, instead of the usual one
hang          methods that get no answer
stall         the method after which the server reads nothing more
library       a file outside the root, which gets a report at the start
delay         seconds before the answer to a method
errors        messages of errors instead of the answers to methods
progress      methods that report 40 % before their answer
version       the version of open files that a rename is for, in the other form of the answer
edit          the answer to a rename, instead of the usual one
log           a file that gets a line for each message and process
"""

import json
import os
import pathlib
import re
import sys
import threading
import time

script = json.loads(sys.argv[1])
texts, lock = {}, threading.Lock()
root = None


def log(line):
    if "log" in script:
        with open(script["log"], "a") as file:
            file.write(line + "\n")


def send(**body):
    data = json.dumps({"jsonrpc": "2.0", **body}).encode()
    data = b"Content-Length: %d\r\n\r\n" % len(data) + data
    with lock:
        # A message can come in pieces.
        for part in (data[:9], data[9:40], data[40:]):
            sys.stdout.buffer.write(part)
            sys.stdout.buffer.flush()


def offset(text, place):
    lines = text.encode("utf-16-le").split("\n".encode("utf-16-le"))
    return sum(len(line) + 2 for line in lines[: place["line"]]) + 2 * place["character"]


def change(uri, changes):
    for edit in changes:
        if "range" in edit:
            text = texts[uri]
            data, ends = text.encode("utf-16-le"), [offset(text, edit["range"][end]) for end in ("start", "end")]
            texts[uri] = (data[: ends[0]] + edit["text"].encode("utf-16-le") + data[ends[1] :]).decode("utf-16-le")
        else:
            texts[uri] = edit["text"]


def find(text, word):
    for number, line in enumerate(text.split("\n")):
        start = line.find(word)
        if start >= 0:
            end = start + len(word)
            yield {"start": {"line": number, "character": start}, "end": {"line": number, "character": end}}


def every_file():
    """The text of each Rust file of the root. An open one wins over the disk."""
    files = {path.as_uri(): path for path in sorted(pathlib.Path(root).rglob("*.rs"))}
    return {uri: texts[uri] if uri in texts else path.read_text() for uri, path in files.items()} | texts


def uses(text, name):
    for number, line in enumerate(text.split("\n")):
        for match in re.finditer(r"\b%s\b" % re.escape(name), line):
            start, end = (len(line[:end].encode("utf-16-le")) // 2 for end in match.span())
            yield {"start": {"line": number, "character": start}, "end": {"line": number, "character": end}}


def name_at(text, place):
    line, character = text.split("\n")[place["line"]], place["character"]
    return next((m[0] for m in re.finditer(r"\w+", line) if m.start() <= character <= m.end()), None)


def symbols(text):
    """Each function from its line to the next line that is only a brace with the same indentation."""
    lines, found = text.split("\n"), []
    for number, line in enumerate(lines):
        if match := re.match(r"( *)(fn|mod) (\w+)", line):
            end = next(n for n in range(number, len(lines)) if lines[n].startswith(match[1] + "}") or "}" in lines[number])
            place = {"line": number, "character": match.start(3)}
            found.append({
                "name": match[3], "kind": 12, "selectionRange": {"start": place, "end": place},
                "range": {
                    "start": {"line": number, "character": len(match[1])}, "end": {"line": end, "character": len(lines[end])},
                },
            })
    return found


def navigate(method, params, uri):
    if method == "workspace/symbol":
        return [
            {"name": item["name"], "kind": 12, "location": {"uri": uri, "range": item["selectionRange"]}}
            for uri, text in every_file().items() for item in symbols(text) if params["query"] in item["name"]
        ]
    if method == "textDocument/documentSymbol":
        return symbols(texts[uri])
    if method == "textDocument/semanticTokens/full":
        data, last = [], 0
        for item in symbols(texts[uri]):
            place = item["selectionRange"]["start"]
            data += [place["line"] - last, place["character"], len(item["name"]), 1, 0]
            last = place["line"]
        return {"data": data}
    if method == "textDocument/codeAction":
        actions = [
            {
                "title": "Remove " + problem["message"], "isPreferred": True,
                "edit": {"changes": {uri: [{"range": problem["range"], "newText": ""}]}},
            } for problem in params["context"]["diagnostics"]
        ]
        return [{"title": "Later", "data": uri}, {"title": "Command", "command": {}},
                {"title": "Both", "edit": {}, "command": {}}] + actions
    if method == "codeAction/resolve":
        start = {"line": 0, "character": 0}
        edits = [{"range": {"start": start, "end": start}, "newText": "late "}]
        return {**params, "edit": {"changes": {uri: edits for uri in every_file()}}}
    name = name_at(texts[uri], params["position"])
    files = every_file()
    if method == "textDocument/definition":
        return [
            {"targetUri": uri, "targetRange": item["range"], "targetSelectionRange": item["selectionRange"]}
            for uri, text in files.items() for item in symbols(text) if item["name"] == name
        ]
    if method == "textDocument/typeDefinition":
        target = script.get("typeDefinitions", {}).get(name)
        if not target:
            return []
        return [
            {"targetUri": uri, "targetRange": item["range"], "targetSelectionRange": item["selectionRange"]}
            for uri, text in files.items() for item in symbols(text) if item["name"] == target
        ]
    if method == "textDocument/references":
        return [{"uri": uri, "range": place} for uri, text in files.items() for place in uses(text, name)]
    if "edit" in script:
        return script["edit"]
    changes = {uri: [{"range": p, "newText": params["newName"]} for p in uses(text, name)] for uri, text in files.items()}
    if "version" in script:
        versions = {uri: script["version"] if uri in texts else None for uri in changes}
        return {"documentChanges": [
            {"textDocument": {"uri": uri, "version": versions[uri]}, "edits": edits} for uri, edits in changes.items()
        ]}
    return {"changes": changes}


def report(uri, version):
    items = [{"range": place, "severity": 1, "code": "E1", "message": "Bad word"} for place in find(texts[uri], "bad")]
    items += [
        {"range": place, "severity": 2, "message": "Unused", "tags": [1]} for place in find(texts[uri], "unused")
    ]
    send(method="textDocument/publishDiagnostics", params={"uri": uri, "version": version, "diagnostics": items})


def answer(method, params):
    global root
    uri = params.get("textDocument", {}).get("uri") if params else None
    if method == "initialize":
        root = params["rootPath"]
        capabilities = {
            "textDocumentSync": {"openClose": True, "change": 2, "save": {"includeText": True}},
            "hoverProvider": True,
            "completionProvider": {"triggerCharacters": [".", ":"]},
            "signatureHelpProvider": {"triggerCharacters": ["(", ","]},
            "documentFormattingProvider": True,
            "definitionProvider": True,
            "typeDefinitionProvider": True,
            "referencesProvider": True,
            "renameProvider": True,
            "documentSymbolProvider": True,
            "workspaceSymbolProvider": True,
            "codeActionProvider": {"resolveProvider": True},
            "semanticTokensProvider": {"legend": {"tokenTypes": ["x", "function"], "tokenModifiers": []}, "full": True},
        }
        return {"capabilities": {**capabilities, **script.get("capabilities", {})}}
    if method == "textDocument/hover":
        return {"contents": {"kind": "markdown", "value": texts[uri]}}
    if method == "textDocument/completion" and "completions" in script:
        return script["completions"]
    if method == "textDocument/completion":
        kind = params["context"].get("triggerCharacter", "none")
        items = [{"label": " apple", "filterText": "apple", "insertText": "apple", "sortText": "2"}]
        start = {"line": 0, "character": 0}
        items[0]["additionalTextEdits"] = [{"range": {"start": start, "end": start}, "newText": "import apple\n"}]
        return {"isIncomplete": True, "items": items + [{"label": "avocado", "detail": kind, "sortText": "1"}]}
    if method == "textDocument/signatureHelp":
        line = texts[uri].split("\n")[params["position"]["line"]][: params["position"]["character"]]
        if "(" not in line or ")" in line:
            return None
        parameters = [{"label": "a: int"}, {"label": [10, 16]}]
        signature = {"label": "f(a: int, b: int)", "parameters": parameters}
        return {"signatures": [signature], "activeParameter": line.count(",")}
    if method == "textDocument/formatting":
        return [{"range": place, "newText": " "} for place in find(texts[uri], "  ")]
    if method != "shutdown":
        return navigate(method, params, uri)
    return None


def reply(id, method, params):
    if method in script.get("errors", {}):
        send(id=id, error={"code": -32803, "message": script["errors"][method]})
    else:
        send(id=id, result=answer(method, params))


log("process %d" % os.getpid())
print("Hello from the server", file=sys.stderr, flush=True)
if script.get("crash") == "start":
    sys.exit(3)
while True:
    length = 0
    while (line := sys.stdin.buffer.readline().strip()):
        length = int(line.split(b":")[1])
    if not length:
        sys.exit(0)
    message = json.loads(sys.stdin.buffer.read(length))
    method, params = message.get("method"), message.get("params")
    log(json.dumps({"method": method, "params": params, "result": message.get("result")}))
    if method and method == script.get("crash"):
        os._exit(3)
    if method and method == script.get("stall"):
        time.sleep(60)
    if method == "initialized":
        registration = {"id": "w", "method": "workspace/didChangeWatchedFiles"}
        send(id="r1", method="client/registerCapability", params={"registrations": [registration]})
        if "library" in script:
            texts[script["library"]] = pathlib.Path(script["library"].removeprefix("file://")).read_text()
            report(script["library"], None)
        send(id="r2", method="workspace/configuration", params={"items": [{}, {}]})
    if method == "textDocument/didOpen":
        texts[params["textDocument"]["uri"]] = params["textDocument"]["text"]
    if method == "textDocument/didChange":
        change(params["textDocument"]["uri"], params["contentChanges"])
    if method in ("textDocument/didOpen", "textDocument/didChange"):
        report(params["textDocument"]["uri"], params["textDocument"]["version"])
    if method == "exit" and "exit" not in script.get("hang", []):
        sys.exit(0)
    if "id" in message and method and method not in script.get("hang", []):
        if method in script.get("progress", []):
            value = {"kind": "begin", "title": "Looking", "percentage": 40}
            send(method="$/progress", params={"token": params["workDoneToken"], "value": value})
        delay = script.get("delay", {}).get(method, 0)
        if delay:
            threading.Timer(delay, reply, (message["id"], method, params)).start()
        else:
            reply(message["id"], method, params)
