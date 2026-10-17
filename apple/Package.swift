// swift-tools-version: 6.0
import PackageDescription

let package = Package(
  name: "KirinoPlayer",
  platforms: [.macOS("15.4"), .iOS("18.4")],
  products: [.library(name: "KirinoPlayer", targets: ["KirinoPlayer"])],
  targets: [
    .target(name: "KirinoPlayer"),
    .testTarget(name: "KirinoPlayerTests", dependencies: ["KirinoPlayer"], path: "Tests"),
  ]
)
