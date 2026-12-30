import Foundation

/// Host-handled Vim commands advertised by an app to `CodeEditor`.
public enum EditorVimCommand: String, CaseIterable, Hashable, Sendable {
    case typeDefinition
    case typeFunctions
    case references
    case fileSymbols
    case workspaceSymbols
    case quickOpen
    case nextTab
    case previousTab
    case quickFix
    case renameSymbol
    case save
    case closeTab
    case saveAndClose
    case nextGitChange
    case previousGitChange
}
