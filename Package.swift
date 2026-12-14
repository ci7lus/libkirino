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
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoAppleBridge.xcframework.zip",
      checksum: "dfc33d60691f1cc869d2cec77fbf270547305b11e2f7932b7eb2385df37de0a5"),
    .binaryTarget(
      name: "KirinoNative_aribcaption",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_aribcaption.xcframework.zip",
      checksum: "31b40331f45080ce96b7c7a9e7280118cbaa653ec937b7a3be6a26db91948391"),
    .binaryTarget(
      name: "KirinoNative_aribtlv_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_aribtlv_0.xcframework.zip",
      checksum: "0576a5796707e775f91df3896044056ef9046b0308c0e8f2b483bbc9c7c6b321"),
    .binaryTarget(
      name: "KirinoNative_avcodec_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_avcodec_63.xcframework.zip",
      checksum: "0555a957c3e1b490a764012b510db654ff16f79217fcc6eed2c7d7db375591bc"),
    .binaryTarget(
      name: "KirinoNative_avfilter_12",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_avfilter_12.xcframework.zip",
      checksum: "4b8424324a41d26b6069b5f9d6688068dafb990b5f145691286529ca801ac256"),
    .binaryTarget(
      name: "KirinoNative_avformat_63",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_avformat_63.xcframework.zip",
      checksum: "d55a711d54bf4f433dd083c2a96d07df8e116b663c9af5151143d6f4395bc25a"),
    .binaryTarget(
      name: "KirinoNative_avutil_61",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_avutil_61.xcframework.zip",
      checksum: "6adcecd1f66ef0307fa230be8e43b61e18a9509fac1debe4aac3d8ae99db3d73"),
    .binaryTarget(
      name: "KirinoNative_plutosvg_0",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_plutosvg_0.xcframework.zip",
      checksum: "39f55b5bb81e4c7894b4294ce2d78f273f642b9215d41a87d4cbf2ebe74df715"),
    .binaryTarget(
      name: "KirinoNative_plutovg_1",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_plutovg_1.xcframework.zip",
      checksum: "45c926761523e9644ed55cff3b795bfaef9f919a588f9e65001582c86b68b011"),
    .binaryTarget(
      name: "KirinoNative_png16_16",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_png16_16.xcframework.zip",
      checksum: "ddd082e88c50bf2f1270b153d926b5de383622baddbe7481e10d6515a9cafa38"),
    .binaryTarget(
      name: "KirinoNative_swresample_7",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_swresample_7.xcframework.zip",
      checksum: "7dc16a0e9348ddedca1bdb92a5efe8de5fb1abf19d0bbab576e62a459f6cec38"),
    .binaryTarget(
      name: "KirinoNative_swscale_10",
      url:
        "https://github.com/ci7lus/libkirino/releases/download/v0.1.1/KirinoNative_swscale_10.xcframework.zip",
      checksum: "b115ab43929fc96707e67844a0d3823f3f6844762afd1ab62c6212f34bf2ed05"),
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
