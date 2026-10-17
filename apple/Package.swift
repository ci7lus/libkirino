// swift-tools-version: 6.0
import PackageDescription

let package = Package(
  name: "KirinoPlayer",
  platforms: [.macOS("15.4"), .iOS("18.4")],
  products: [.library(name: "KirinoPlayer", targets: ["KirinoPlayer"])],
  targets: [
    .target(name: "KirinoAppleBridge", publicHeadersPath: "include"),
    .target(name: "KirinoPlayer", dependencies: ["KirinoAppleBridge"]),
    .testTarget(
      name: "KirinoPlayerTests", dependencies: ["KirinoPlayer", "KirinoAppleBridge"], path: "Tests"),
  ],
  cxxLanguageStandard: .cxx20
)
