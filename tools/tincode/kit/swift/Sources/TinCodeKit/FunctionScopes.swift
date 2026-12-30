import Foundation

/// Only explicit choices update the fallback. Viewing another file never pins it.
struct FunctionScopes {
    var defaults: UserDefaults = .standard
    private let last = "expressionFunctions.lastScope"

    func choice(for file: String?) -> String {
        file.flatMap { defaults.string(forKey: key($0)) } ?? defaults.string(forKey: last) ?? "all"
    }

    func select(_ scope: String, for file: String?) {
        guard ["all", "local", "imported", "workspace", "std"].contains(scope) else { return }
        defaults.set(scope, forKey: last)
        if let file { defaults.set(scope, forKey: key(file)) }
    }

    private func key(_ file: String) -> String { "expressionFunctions.scope." + file }
}
