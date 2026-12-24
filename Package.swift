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
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoAppleBridge.xcframework.zip",
      checksum: "6dec377e655126c6d7c093c7b7f638805adcc6695300d0f780e7123bbd5fa9e3"),
    .binaryTarget(
      name: "KirinoNative_aribcaption",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_aribcaption.xcframework.zip",
      checksum: "31116f8d112c15e0fc13012898d05144a518102fb375d620af0025b804bc357e"),
    .binaryTarget(
      name: "KirinoNative_aribtlv_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_aribtlv_0.xcframework.zip",
      checksum: "f13bd087d3b98982ea9ac2762324b2c6b429d26f96ad503a1ee62d81a5c05a0a"),
    .binaryTarget(
      name: "KirinoNative_avcodec_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_avcodec_63.xcframework.zip",
      checksum: "d6f1af62352792da68c53e10275372f5b68cef73491630943edbb064b967aa9a"),
    .binaryTarget(
      name: "KirinoNative_avfilter_12",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_avfilter_12.xcframework.zip",
      checksum: "6af800089f816fad4178061f03c2f9af334059f345da925617faf09f6f628b54"),
    .binaryTarget(
      name: "KirinoNative_avformat_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_avformat_63.xcframework.zip",
      checksum: "51635ea095567fd23f105418aff76d5d77eb3fb9c2bb73933b64ce9012618937"),
    .binaryTarget(
      name: "KirinoNative_avutil_61",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_avutil_61.xcframework.zip",
      checksum: "82cfee32155b21467920896dcb6159e3bf0d5b82aafe62f9b6b4fb9b0b686970"),
    .binaryTarget(
      name: "KirinoNative_plutosvg_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_plutosvg_0.xcframework.zip",
      checksum: "49bb1954b570537a9d02c9cefc3fdb7e5eb866cb7ea0d69b00447de041791a48"),
    .binaryTarget(
      name: "KirinoNative_plutovg_1",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_plutovg_1.xcframework.zip",
      checksum: "096292d8ca971afea272477522665b290a03370dae6ba0714b22992de4bfc6da"),
    .binaryTarget(
      name: "KirinoNative_png16_16",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_png16_16.xcframework.zip",
      checksum: "6556c9889c7e8246a8348061b0cc000d871b2cfb0e7e510438978037f6d82c07"),
    .binaryTarget(
      name: "KirinoNative_swresample_7",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_swresample_7.xcframework.zip",
      checksum: "8d869f1e4f03849ed2c59362afbbe08c1f1f62f6bfce08ec238b58c2c17139a5"),
    .binaryTarget(
      name: "KirinoNative_swscale_10",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoNative_swscale_10.xcframework.zip",
      checksum: "8053a20de84b6d487f5b0381a8709bfdc2432cd6608edcb127f9532fb7b498d6"),
    .binaryTarget(
      name: "KirinoMediaReader",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.2.0/KirinoMediaReader.xcframework.zip",
      checksum: "f3294abfd3026532c52351350207bc4f73ee64e6109add81e964b5eaf6cdc09e"),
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
