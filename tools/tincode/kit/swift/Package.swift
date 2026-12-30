// swift-tools-version: 6.0

import PackageDescription

let package = Package(
    name: "TinCodeKit",
    platforms: [.macOS(.v15)],
    products: [
        // Plain values, for code without a user interface.
        .library(name: "EditorModels", targets: ["EditorModels"]),
        .library(name: "TinCodeKit", targets: ["TinCodeKit"]),
    ],
    targets: [
        .target(name: "EditorModels"),
        .target(name: "TinCodeKit", dependencies: ["EditorModels"], resources: [.copy("Resources/WebRuntime")]),
        .testTarget(name: "TinCodeKitTests", dependencies: ["TinCodeKit", "EditorModels"]),
    ]
)
