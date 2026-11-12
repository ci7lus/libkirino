import Foundation
// swift-tools-version: 6.0
import PackageDescription

let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
  .path
let environment = ProcessInfo.processInfo.environment
let dependencies =
  environment["KIRINO_DEPS_PREFIX"] ?? "\(root)/.local/prefix/video-owned/macos-arm64"
let coreBuild = environment["KIRINO_CORE_BUILD"] ?? "\(root)/.local/build/core"
let deinterlaceBuild = environment["KIRINO_DEINTERLACE_BUILD"] ?? "\(root)/.local/build/deinterlace"
let package = Package(
  name: "KirinoPlayer",
  platforms: [.macOS("15.4"), .iOS("18.4")],
  products: [.library(name: "KirinoPlayer", targets: ["KirinoPlayer"])],
  targets: [
    .target(
      name: "KirinoAppleBridge", publicHeadersPath: "include",
      cxxSettings: [
        .unsafeFlags([
          "-fobjc-arc", "-I\(dependencies)/include", "-I\(root)/core/src",
          "-I\(root)/deinterlace/include",
        ])
      ],
      linkerSettings: [
        .unsafeFlags([
          "-L\(coreBuild)", "-lkirino_core", "-lkirino_analysis", "-L\(deinterlaceBuild)",
          "-lKirinoDeinterlace",
          "-L\(dependencies)/lib", "-lavutil", "-lswscale", "-lswresample", "-Xlinker",
          "-rpath",
          "-Xlinker", coreBuild, "-Xlinker", "-rpath", "-Xlinker", deinterlaceBuild,
          "-Xlinker",
          "-rpath", "-Xlinker", "\(dependencies)/lib",
        ]), .linkedFramework("Foundation"), .linkedFramework("CoreVideo"),
        .linkedFramework("CoreMedia"), .linkedFramework("AudioToolbox"), .linkedFramework("Metal"),
      ]),
    .target(
      name: "KirinoPlayer", dependencies: ["KirinoAppleBridge"],
      resources: [.copy("Output/Shaders"), .copy("PrivacyInfo.xcprivacy")]),
    .testTarget(
      name: "KirinoPlayerTests", dependencies: ["KirinoPlayer", "KirinoAppleBridge"],
      path: "Tests"),
  ],
  cxxLanguageStandard: .cxx20
)
