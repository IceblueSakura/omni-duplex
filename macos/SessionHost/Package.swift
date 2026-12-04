// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "OmniSessionHost", platforms: [.macOS(.v14)],
    products: [
        .library(name: "OmniSessionHost", targets: ["OmniSessionHost"]),
        .executable(name: "omni-session-host", targets: ["SessionCLI"]),
    ],
    targets: [.target(name: "OmniSessionHost"), .executableTarget(name: "SessionCLI", dependencies: ["OmniSessionHost"])])
