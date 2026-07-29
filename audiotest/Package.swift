// swift-tools-version:5.9
import PackageDescription

let package = Package(
    name: "audiotest",
    platforms: [.macOS(.v13)],
    targets: [
        .executableTarget(name: "audiotest", path: "Sources/audiotest")
    ]
)
