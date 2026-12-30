// swift-tools-version: 6.0

import PackageDescription

let package = Package(
    name: "TinCode",
    platforms: [.macOS(.v15)],
    products: [.executable(name: "TinCode", targets: ["TinCodeApp"])],
    dependencies: [.package(name: "TinCodeKit", path: "../../kit/swift")],
    targets: [
        // Files, workspaces and saving, without a user interface.
        .target(name: "TinCodeCore", dependencies: [.product(name: "EditorModels", package: "TinCodeKit")]),
        .executableTarget(
            name: "TinCodeApp",
            dependencies: [
                "TinCodeCore", .product(name: "TinCodeKit", package: "TinCodeKit"),
                .product(name: "EditorModels", package: "TinCodeKit"),
            ],
            resources: [.copy("Resources/TinCode.icns")]),
        .testTarget(
            name: "TinCodeCoreTests",
            dependencies: ["TinCodeCore", .product(name: "EditorModels", package: "TinCodeKit")]),
        .testTarget(
            name: "TinCodeAppTests",
            dependencies: [
                "TinCodeApp", "TinCodeCore", .product(name: "TinCodeKit", package: "TinCodeKit"),
                .product(name: "EditorModels", package: "TinCodeKit"),
            ]),
    ]
)
