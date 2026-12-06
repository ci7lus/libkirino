// swift-tools-version: 6.0
// SPDX-License-Identifier: MPL-2.0
import PackageDescription

let package = Package(
  name: "KirinoPlayer",
  platforms: [.macOS("15.4"), .iOS("18.4")],
  products: [.library(name: "KirinoPlayer", targets: ["KirinoPlayer"])],
  targets: [
    .binaryTarget(
      name: "KirinoAppleBridge",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoAppleBridge.xcframework.zip",
      checksum: "fae59246c02b483d71e31daa513d0288197fe095f34025f87b4039306d923189"),
    .binaryTarget(
      name: "KirinoNative_aribcaption",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_aribcaption.xcframework.zip",
      checksum: "278f56ec7fd1524fd51da5edaccb34caf1439dfc6bf2ed19adda9d6056a98116"),
    .binaryTarget(
      name: "KirinoNative_aribtlv_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_aribtlv_0.xcframework.zip",
      checksum: "1f48fc300a063675c1c5039bdc1ca9327f946f90ea0a55ceb99580a745b346aa"),
    .binaryTarget(
      name: "KirinoNative_avcodec_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_avcodec_63.xcframework.zip",
      checksum: "a83986aaae255b12f63cf3875608b78c5ca7ad40c24023915bbb23bcd1edbb98"),
    .binaryTarget(
      name: "KirinoNative_avfilter_12",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_avfilter_12.xcframework.zip",
      checksum: "9a8f1da4012f89c44ca40134b3db8193bd9998ad41ac48fa8455b5eaec9c2a54"),
    .binaryTarget(
      name: "KirinoNative_avformat_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_avformat_63.xcframework.zip",
      checksum: "f5d7fef617bdf3cfdafa6bd63d587c6a08608c34ba590f0335363fbc52591b05"),
    .binaryTarget(
      name: "KirinoNative_avutil_61",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_avutil_61.xcframework.zip",
      checksum: "ff0eb5d7e5fc6d29bb73805f64b5fe8f91bac2f7a8b9a2632e08aed7351ca542"),
    .binaryTarget(
      name: "KirinoNative_plutosvg_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_plutosvg_0.xcframework.zip",
      checksum: "cc2f2667ecccf883dfa5306b3db4f66c3e60640709887499d02172ee6e641d68"),
    .binaryTarget(
      name: "KirinoNative_plutovg_1",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_plutovg_1.xcframework.zip",
      checksum: "39a0068d5d9b2af9563b4e7f1bf31d6137ac0474389b5d3628fdbea6a8b77571"),
    .binaryTarget(
      name: "KirinoNative_png16_16",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_png16_16.xcframework.zip",
      checksum: "15d9c6b1292d2e1eb48ea49c78568e58db71f97674a952814a8070cf71cba526"),
    .binaryTarget(
      name: "KirinoNative_swresample_7",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_swresample_7.xcframework.zip",
      checksum: "7446bd67f7839db62b2bc85e67a447deae9dc5b327908f1f623b39a662267ecd"),
    .binaryTarget(
      name: "KirinoNative_swscale_10",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoNative_swscale_10.xcframework.zip",
      checksum: "acb290ae69b10b075aa62dc45c6c4a7222eeadf99039b67f907101e3304a9053"),
    .target(
      name: "KirinoPlayer",
      dependencies: [
        "KirinoAppleBridge",
        "KirinoNative_aribcaption",
        "KirinoNative_aribtlv_0",
        "KirinoNative_avcodec_63",
        "KirinoNative_avfilter_12",
        "KirinoNative_avformat_63",
        "KirinoNative_avutil_61",
        "KirinoNative_plutosvg_0",
        "KirinoNative_plutovg_1",
        "KirinoNative_png16_16",
        "KirinoNative_swresample_7",
        "KirinoNative_swscale_10",
      ],
      path: "apple/Sources/KirinoPlayer",
      resources: [.copy("Output/Shaders"), .copy("PrivacyInfo.xcprivacy")]),
  ]
)
