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
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoAppleBridge.xcframework.zip",
      checksum: "cce3582bbf6889c5f8b4c7355c43af35725d747d9214862f9ba13afa2dbb9a2f"),
    .binaryTarget(
      name: "KirinoNative_aribcaption",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_aribcaption.xcframework.zip",
      checksum: "e4bc48fb8979b769c9fed2f781d41ec7d784de56a7654472e3852128f15048dc"),
    .binaryTarget(
      name: "KirinoNative_aribtlv_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_aribtlv_0.xcframework.zip",
      checksum: "4b8d449b541f54e3ea913ec4348c2a34e628f24353eb949599a631d21903fae7"),
    .binaryTarget(
      name: "KirinoNative_avcodec_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_avcodec_63.xcframework.zip",
      checksum: "58f3cbf64dbf7af3d1cb97fe875d9a5a9ca0e0dfa14491d9f03d09688aaad1aa"),
    .binaryTarget(
      name: "KirinoNative_avfilter_12",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_avfilter_12.xcframework.zip",
      checksum: "a0fc20521c7fce9de5c964b892ff2d093014d67a74d4d46f8561798d791a6ef4"),
    .binaryTarget(
      name: "KirinoNative_avformat_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_avformat_63.xcframework.zip",
      checksum: "dbc84eb2fc3383efd018346abf15aeb11e57da1faef3d3a510327561f4e9b5e5"),
    .binaryTarget(
      name: "KirinoNative_avutil_61",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_avutil_61.xcframework.zip",
      checksum: "ae49d4e82d1b2d7304a2aca61a4ed02cecf51c445fc88b8cb63fdf14d6fac626"),
    .binaryTarget(
      name: "KirinoNative_plutosvg_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_plutosvg_0.xcframework.zip",
      checksum: "4713c1fe149159e707bfe5191f2a7fa030bd5ac2db9b64004d3a5c8a99bcc986"),
    .binaryTarget(
      name: "KirinoNative_plutovg_1",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_plutovg_1.xcframework.zip",
      checksum: "c679f49b0ce15d5aef27c60aafbaa988c57905032bcc78423d1ebc1430ba5aac"),
    .binaryTarget(
      name: "KirinoNative_png16_16",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_png16_16.xcframework.zip",
      checksum: "4501db16f3b7bfa7d5884868ac6dce2a372ac94bf83f07673dcb63bff63258a3"),
    .binaryTarget(
      name: "KirinoNative_swresample_7",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_swresample_7.xcframework.zip",
      checksum: "8cf0269503089d19543b6242657ad774ee90ec494179266daba6c41d58790e10"),
    .binaryTarget(
      name: "KirinoNative_swscale_10",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoNative_swscale_10.xcframework.zip",
      checksum: "0dfbd1ebd0a5116c7980296e37abf2f8b8ac783c8562064a7fe3336a49015f65"),
    .binaryTarget(
      name: "KirinoMediaReader",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.1/KirinoMediaReader.xcframework.zip",
      checksum: "39c9a5239c17aa40403d04f342efaf8ad4577c6c983fc0ee2027d2ec16eb19a3"),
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
