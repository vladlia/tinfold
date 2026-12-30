import Foundation

public struct EditorSourceLocator: Codable, Sendable {
    public let path: String
    public let line, character: Int
    public var position: EditorPosition { EditorPosition(line: line, character: character) }
}

public struct EditorCallPlanPart: Codable, Sendable {
    public let text, hole, borrow: String?
    public let expression: Bool?
    public let index: Int?
}

public struct EditorFunctionHint: Codable, Sendable {
    public struct Plan: Codable, Sendable {
        public let parts: [EditorCallPlanPart]
    }
    public struct Import: Codable, Sendable {
        public let range: EditorRange
        public let newText: String
    }
    public let id, tier, name, qualifier, module, signature, doc: String
    public let bucket: Int
    public let matchParam: [Int]
    public let matchRole: String?
    public let consumes: Bool
    public let callPlan: Plan
    public let importEdit: Import?
    public let sourceLocator: EditorSourceLocator
}

public struct EditorExpressionFunctions: Codable, Sendable {
    public let status, type: String
    public let canWrap, truncated: Bool
    public let indexRevision, totalMatched: Int
    public let exprRange: EditorRange?
    public let argRanges: [EditorRange]?
    public let items: [EditorFunctionHint]

    public init?(_ reply: Any?) {
        guard let reply, JSONSerialization.isValidJSONObject(reply),
            let data = try? JSONSerialization.data(withJSONObject: reply),
            let decoded = try? JSONDecoder().decode(Self.self, from: data)
        else { return nil }
        self = decoded
    }

    public var bridgePayload: Any {
        (try? JSONSerialization.jsonObject(with: JSONEncoder().encode(self))) ?? NSNull()
    }
}
