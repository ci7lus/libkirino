// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class NativeSeekRateTests: XCTestCase, @unchecked Sendable {
  func testPhysicalTransportRateAndSelectionInvalidation() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/group3-images.ts"))
    var rates: [RecordingSeekRate.Value] = []
    for size in [188, 192, 204] {
      var wrapped = Data()
      for offset in stride(from: 0, to: data.count, by: 188) {
        if size == 192 { wrapped.append(Data(repeating: 0, count: 4)) }
        wrapped.append(data.subdata(in: offset..<(offset + 188)))
        if size == 204 { wrapped.append(Data(repeating: 0, count: 16)) }
      }
      let url = FileManager.default.temporaryDirectory.appendingPathComponent(
        UUID().uuidString + ".ts")
      try wrapped.write(to: url)
      defer { try? FileManager.default.removeItem(at: url) }
      let input = FileInput(url: url)
      _ = try await input.open()
      defer { input.cancel() }
      let native = try NativeInput(input)
      var source = native.source
      var config = KirinoAppleWorkerConfig()
      var raw: OpaquePointer?
      XCTAssertEqual(kirino_apple_worker_open(&source, &config, &raw), KIRINO_OK)
      let worker = try XCTUnwrap(raw)
      defer {
        kirino_apple_worker_destroy(worker)
        withExtendedLifetime(native) {}
      }
      var demand = KirinoAppleDemand(audio: true, video: true, position: .init())
      var view = KirinoAppleStepView()
      for _ in 0..<4096 {
        _ = kirino_apple_worker_step(worker, &demand, &view)
        if view.seek_rate.available { break }
        for offer in [view.audio, view.video] where offer.available {
          var media: OpaquePointer?
          _ = kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media)
          if let media { kirino_apple_media_release(media) }
        }
      }
      let rate = RecordingSeekRate(view.seek_rate, generation: 1)
      rates.append(try XCTUnwrap(rate.value))
      XCTAssertGreaterThan(rate.scope.track.value, 0)
      let before = view
      var command = KirinoVideoSelectionCommand()
      command.mode = KIRINO_SELECT_DISABLED
      command.source = view.seek_rate.observation.source
      command.revision = 2
      var result = KirinoSelectionResult()
      XCTAssertEqual(kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
      demand = KirinoAppleDemand(audio: false, video: false, position: .init())
      _ = kirino_apple_worker_step(worker, &demand, &view)
      XCTAssertEqual(view.input_bytes, before.input_bytes)
      XCTAssertFalse(view.seek_rate.available)
      XCTAssertGreaterThan(view.seek_rate.revision, before.seek_rate.revision)
      XCTAssertNotEqual(view.seek_rate.track.value, before.seek_rate.track.value)
      demand.audio = true
      for _ in 0..<4096 {
        let status = kirino_apple_worker_step(worker, &demand, &view)
        if view.seek_rate.available { break }
        if view.audio.available {
          var media: OpaquePointer?
          _ = kirino_apple_worker_receive(worker, KIRINO_MEDIA_AUDIO, view.audio.sequence, &media)
          if let media { kirino_apple_media_release(media) }
        }
        if status == KIRINO_END { break }
      }
      XCTAssertTrue(view.seek_rate.available)
      XCTAssertNotEqual(view.seek_rate.track.value, before.seek_rate.track.value)
    }
    for (index, size) in [188, 192, 204].enumerated() {
      XCTAssertEqual(rates[index].intervalMicroseconds, rates[0].intervalMicroseconds)
      XCTAssertEqual(rates[index].byteDelta * 188, rates[0].byteDelta * UInt64(size))
    }
  }
}
