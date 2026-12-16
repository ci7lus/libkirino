// swift-tools-version: 6.0
// SPDX-License-Identifier: MPL-2.0
import PackageDescription

let package = Package(
  name: "KirinoPlayer",
  platforms: [.macOS("15.4"), .iOS("18.4")],
  products: [
    .library(name: "KirinoPlayer", targets: ["KirinoPlayer"]),
    .library(
      name: "KirinoMediaReader",
      targets: [
        "KirinoMediaReader",
        "KirinoNative_aribcaption",
        "KirinoNative_aribtlv_0",
        "KirinoNative_avcodec_63",
        "KirinoNative_avformat_63",
        "KirinoNative_avutil_61",
        "KirinoNative_plutosvg_0",
        "KirinoNative_plutovg_1",
        "KirinoNative_png16_16",
        "KirinoNative_swresample_7",
        "KirinoNative_swscale_10",
      ]),
  ],
  targets: [
    .binaryTarget(
      name: "KirinoAppleBridge",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoAppleBridge.xcframework.zip",
      checksum: "d2ed8c5b1361a75b6f1242b48ceb098d7626f57e41d741a6b32a4d4ec41118a3"),
    .binaryTarget(
      name: "KirinoNative_aribcaption",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_aribcaption.xcframework.zip",
      checksum: "31e9a17e841be3f9e7ecaf2365a929e9a21c05bd63e39f3ed37cac2d3af11966"),
    .binaryTarget(
      name: "KirinoNative_aribtlv_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_aribtlv_0.xcframework.zip",
      checksum: "0eff374bedb31d5a186c61b0581f54082e42682a78f211c771da9a7ad4ae6c87"),
    .binaryTarget(
      name: "KirinoNative_avcodec_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_avcodec_63.xcframework.zip",
      checksum: "de994065e141ac935cda8707a63fcd7c75bde8967e75323deaac0cec616f2c82"),
    .binaryTarget(
      name: "KirinoNative_avfilter_12",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_avfilter_12.xcframework.zip",
      checksum: "2bc34c2750cf8fcae5cfc12db1cce807899f201ccf45c4c7b898572d8ec29f91"),
    .binaryTarget(
      name: "KirinoNative_avformat_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_avformat_63.xcframework.zip",
      checksum: "c319df156826e626a0326b4af4b8ed6b667f76c9609a17ee168fec08fef8fcc8"),
    .binaryTarget(
      name: "KirinoNative_avutil_61",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_avutil_61.xcframework.zip",
      checksum: "b0c66c76e4efa194ea4e0f790a41d35a08db9a9f4e09c5bfefb7e6705f474b2e"),
    .binaryTarget(
      name: "KirinoNative_plutosvg_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_plutosvg_0.xcframework.zip",
      checksum: "94bf5daf525f3364c470e6a9296719cb6088c66601d44e0435bd8fca5e3bb1d5"),
    .binaryTarget(
      name: "KirinoNative_plutovg_1",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_plutovg_1.xcframework.zip",
      checksum: "7fa36f01ead5d28aea7a6d768d43b05c74684906b58b0adac47a6ca9f381e1b3"),
    .binaryTarget(
      name: "KirinoNative_png16_16",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_png16_16.xcframework.zip",
      checksum: "ab94f5ab79aba7579d3129809f5a0d5a51f06978a912d92a0aa6dfcaea71e7a9"),
    .binaryTarget(
      name: "KirinoNative_swresample_7",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_swresample_7.xcframework.zip",
      checksum: "d0e33d4ffc3721d47dc4527de89f961930821c1b0f98877ab3a2b5a3baccd2a7"),
    .binaryTarget(
      name: "KirinoNative_swscale_10",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoNative_swscale_10.xcframework.zip",
      checksum: "4bc881d24d850ac939bf0e5c1bdd2229888a272f34101e8ceee372517bdcabc2"),
    .binaryTarget(
      name: "KirinoMediaReader",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.2/KirinoMediaReader.xcframework.zip",
      checksum: "b812172e3da39f73e379a98c6428fd10d56f5c3d07a819d8978c2d9581ce0f5e"),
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
