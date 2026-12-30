import EditorModels
import Foundation

public enum LanguageFeature {
    case hover, completion, signature, formatting, definition, typeDefinition, references, rename, symbols, workspaceSymbols, actions, tokens
    /// The server's own way to find the code of a declaration.
    case source, functions, typeFunctions
    /// Showing a declaration, which works with `source` or `definition`.
    case peek
}

/// What a server can do, from its answer to `initialize`.
struct Capabilities {
    enum Sync: Int { case none, full, incremental }

    private(set) var features: Set<LanguageFeature>
    private(set) var triggers = EditorTriggers()
    private(set) var sync = Sync.none
    /// Whether the server wants to know which files are open.
    private(set) var followsTabs = false
    /// Nil if the server doesn't want to know about saves.
    private(set) var savesWithText: Bool?
    /// The kinds of semantic tokens, which the answers count.
    private(set) var tokenTypes: [String] = []
    /// The name of the server's own request for the code of a declaration.
    private(set) var sourceRequest: String?
    /// Whether the server can make the edit of a code action later.
    private(set) var resolvesActions = false

    init(_ answer: Any?) {
        let all = (answer as? [String: Any])?["capabilities"] as? [String: Any] ?? [:]
        let providers: [(LanguageFeature, String)] = [
            (.hover, "hoverProvider"), (.completion, "completionProvider"), (.signature, "signatureHelpProvider"),
            (.formatting, "documentFormattingProvider"), (.definition, "definitionProvider"),
            (.typeDefinition, "typeDefinitionProvider"),
            (.references, "referencesProvider"), (.rename, "renameProvider"), (.symbols, "documentSymbolProvider"),
            (.workspaceSymbols, "workspaceSymbolProvider"), (.actions, "codeActionProvider"),
        ]
        // A provider is an object, or only true.
        features = Set(providers.filter { all[$0.1] is [String: Any] || all[$0.1] as? Bool == true }.map(\.0))
        if let tokens = all["semanticTokensProvider"] as? [String: Any],
            tokens["full"] is [String: Any] || tokens["full"] as? Bool == true,
            let types = (tokens["legend"] as? [String: Any])?["tokenTypes"] as? [String]
        {
            features.insert(.tokens)
            tokenTypes = types
        }
        sourceRequest = (all["experimental"] as? [String: Any])?["sourceRequest"] as? String
        if let experimental = all["experimental"] as? [String: Any],
            experimental["expressionFunctionsRequest"] as? String == "tinfold/expressionFunctions",
            experimental["resolveSourceRequest"] as? String == "tinfold/resolveSource"
        { features.insert(.functions) }
        if let experimental = all["experimental"] as? [String: Any],
            experimental["typeFunctionsRequest"] as? String == "tinfold/typeFunctions"
        { features.insert(.typeFunctions) }
        if sourceRequest != nil { features.insert(.source) }
        if !features.isDisjoint(with: [.source, .definition]) { features.insert(.peek) }
        resolvesActions = (all["codeActionProvider"] as? [String: Any])?["resolveProvider"] as? Bool ?? false
        func characters(_ provider: String, _ key: String) -> String {
            ((all[provider] as? [String: Any])?[key] as? [String] ?? []).joined()
        }
        triggers.completion = characters("completionProvider", "triggerCharacters")
        triggers.signature =
            characters("signatureHelpProvider", "triggerCharacters")
            + characters("signatureHelpProvider", "retriggerCharacters")
        // The older form is only the number.
        let options = all["textDocumentSync"] as? [String: Any]
        sync = (options?["change"] ?? all["textDocumentSync"]).flatMap { $0 as? Int }.flatMap(Sync.init) ?? .none
        followsTabs = options.map { $0["openClose"] as? Bool == true } ?? (sync != .none)
        if let save = options?["save"] as? [String: Any] {
            savesWithText = save["includeText"] as? Bool ?? false
        } else if options?["save"] as? Bool == true || options == nil && sync != .none {
            savesWithText = false
        }
    }

    /// What TinCode tells a server first: the root, and what the editor can show.
    static func handshake(_ launch: Launch, _ root: String) -> [String: Any] {
        let uri = Paths.uri(root, isFolder: true), text = ["plaintext", "markdown"]
        var parameters: [String: Any] = [
            "processId": ProcessInfo.processInfo.processIdentifier, "clientInfo": ["name": "TinCode"],
            "rootPath": root, "rootUri": uri, "workspaceFolders": [["uri": uri, "name": Paths.name(root)]],
            "capabilities": [
                "general": ["positionEncodings": ["utf-16"]],
                "workspace": [
                    "workspaceFolders": true, "configuration": true,
                    "didChangeWatchedFiles": ["dynamicRegistration": true],
                    "workspaceEdit": ["documentChanges": true], "symbol": [String: Any](),
                    "semanticTokens": ["refreshSupport": true],
                ],
                "textDocument": [
                    "synchronization": ["didSave": true],
                    "publishDiagnostics": [
                        "relatedInformation": true, "versionSupport": true, "tagSupport": ["valueSet": [1, 2]],
                    ],
                    "completion": [
                        "contextSupport": true,
                        "completionItem": ["snippetSupport": false, "documentationFormat": text],
                    ],
                    "hover": ["contentFormat": ["markdown", "plaintext"]],
                    "signatureHelp": [
                        "signatureInformation": [
                            "documentationFormat": text, "activeParameterSupport": true,
                            "parameterInformation": ["labelOffsetSupport": true],
                        ]
                    ],
                    "formatting": [String: Any](), "references": [String: Any](), "rename": [String: Any](),
                    "definition": ["linkSupport": true],
                    "typeDefinition": ["linkSupport": true],
                    "documentSymbol": ["hierarchicalDocumentSymbolSupport": true],
                    "codeAction": [
                        "codeActionLiteralSupport": ["codeActionKind": ["valueSet": ["", "quickfix", "refactor"]]],
                        "isPreferredSupport": true, "disabledSupport": true, "dataSupport": true,
                        "resolveSupport": ["properties": ["edit"]],
                    ],
                    "semanticTokens": [
                        "requests": ["full": true], "formats": ["relative"], "tokenModifiers": [String](),
                        "tokenTypes": [
                            "namespace", "type", "class", "enum", "interface", "struct", "typeParameter",
                            "parameter", "variable", "property", "enumMember", "function", "method", "macro",
                        ],
                    ],
                ],
            ],
        ]
        if let options = launch.options {
            parameters["initializationOptions"] = try? JSONSerialization.jsonObject(
                with: Data(options.utf8), options: .fragmentsAllowed)
        }
        return parameters
    }
}
