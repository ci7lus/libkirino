// swift-tools-version: 6.0
// SPDX-License-Identifier: MPL-2.0
import PackageDescription

let package = Package(
  name: "PlaybackProbe",
  platforms: [.macOS("15.4")],
  dependencies: [.package(path: "../../apple")],
  targets: [
    .executableTarget(
      name: "playback-probe", dependencies: [.product(name: "KirinoPlayer", package: "apple")],
      path: ".", exclude: ["Package.swift"])
  ]
)
