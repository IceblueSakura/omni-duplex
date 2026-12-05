// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "OmniSessionHost", platforms: [.macOS(.v14)],
    products: [
        .library(name: "OmniSessionHost", targets: ["OmniSessionHost"]),
        .executable(name: "omni-session-host", targets: ["SessionCLI"]),
        .executable(name: "omni-helper-check", targets: ["HelperCheck"]),
    ],
    targets: [
        .target(name: "OmniSessionHost"),
        .executableTarget(name: "SessionCLI", dependencies: ["OmniSessionHost"]),
        .executableTarget(name: "HelperCheck", dependencies: ["OmniSessionHost"]),
        .testTarget(name: "OmniSessionHostTests", dependencies: ["OmniSessionHost"]),
    ])
