// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class NativeSchedulingTests: XCTestCase, @unchecked Sendable {
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/audio-delivery-interlaced.ts")
  }
  private func native<T: Sendable>(
    packetCount: Int = 0, recoveryMilliseconds: UInt32 = 0, path: String? = nil,
    videoPacketBytes: Int = 0,
    _ body: @escaping @Sendable (OpaquePointer) throws -> T
  ) async throws -> T {
    let input = FileInput(
      url: path.map {
        fixture.deletingLastPathComponent().deletingLastPathComponent()
          .appendingPathComponent($0)
      } ?? fixture)
    _ = try await input.open()
    return try await withCheckedThrowingContinuation { completion in
      DispatchQueue.global().async {
        do {
          let reader = try NativeInput(input)
          var source = reader.source
          var config = KirinoAppleWorkerConfig()
          config.max_packet_count = packetCount
          config.max_video_packet_bytes = videoPacketBytes
          config.demux.max_recovery_milliseconds = recoveryMilliseconds
          var raw: OpaquePointer?
          XCTAssertEqual(openTestMediaWorker(&source, &config, &raw), KIRINO_OK)
          let worker = try XCTUnwrap(raw)
          defer {
            kirino_apple_worker_destroy(worker)
            withExtendedLifetime(reader) {}
          }
          completion.resume(returning: try body(worker))
        } catch { completion.resume(throwing: error) }
      }
    }
  }
  func testHeldInterlacedVideoOfferKeepsAudioAndIndependentEOFProgress() async throws {
    let reference = try await native { worker in
      var pts: [CMTime] = []
      for _ in 0..<20000 {
        var media: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &media)
        if let media {
          if kirino_apple_media_view(media)!.pointee.kind == KIRINO_MEDIA_VIDEO {
            pts.append(
              CMSampleBufferGetPresentationTimeStamp(
                kirino_apple_media_sample(media)!))
          }
          kirino_apple_media_release(media)
        }
        if status == KIRINO_END { break }
      }
      return pts
    }
    XCTAssertGreaterThan(reference.count, 60)
    try await native { worker in
      var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
      var held: KirinoAppleMediaOffer?
      var audioPTS: [CMTime] = []
      var samples = 0
      var drained = false
      var observedAudioBytes = 0
      var observedVideoBytes = 0
      for _ in 0..<20000 {
        var view = KirinoAppleStepView()
        let status = kirino_apple_worker_step(worker, &demand, &view)
        XCTAssertTrue(status == KIRINO_OK || status == KIRINO_AGAIN)
        observedAudioBytes = max(observedAudioBytes, view.audio_packet_bytes)
        observedVideoBytes = max(observedVideoBytes, view.video_packet_bytes)
        XCTAssertGreaterThanOrEqual(view.peak_audio_packet_bytes, observedAudioBytes)
        XCTAssertGreaterThanOrEqual(view.peak_video_packet_bytes, observedVideoBytes)
        if view.video.available {
          if let held {
            XCTAssertEqual(view.video.sequence, held.sequence)
            XCTAssertEqual(
              view.video.media.video_sample_serial, held.media.video_sample_serial)
            XCTAssertEqual(
              view.video.media.video_frame_serial, held.media.video_frame_serial)
            XCTAssertEqual(
              view.video.media.video_output_index, held.media.video_output_index)
          } else {
            held = view.video
          }
        }
        if view.audio.available {
          var raw: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(
              worker, KIRINO_MEDIA_AUDIO, view.audio.sequence, &raw), KIRINO_OK)
          let media = try XCTUnwrap(raw)
          let sample = try XCTUnwrap(kirino_apple_media_sample(media))
          audioPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
          samples += CMSampleBufferGetNumSamples(sample)
          kirino_apple_media_release(media)
        }
        XCTAssertEqual(view.video_overflows, 0)
        XCTAssertLessThanOrEqual(view.video_packet_bytes, 16 * 1024 * 1024)
        XCTAssertLessThanOrEqual(view.kd_intervals, 8)
        if view.audio_drained {
          drained = true
          break
        }
      }
      XCTAssertTrue(drained, "Held video cannot suppress independently drained audio")
      XCTAssertEqual(audioPTS.count, 95)
      XCTAssertEqual(samples, 97280)
      XCTAssertEqual(Set(audioPTS.map { CMTimeGetSeconds($0) }).count, audioPTS.count)
      var restored: [CMTime] = []
      let offer = try XCTUnwrap(held)
      var raw: OpaquePointer?
      XCTAssertEqual(
        kirino_apple_worker_receive(worker, KIRINO_MEDIA_VIDEO, offer.sequence + 1, &raw),
        KIRINO_AGAIN)
      XCTAssertNil(raw)
      XCTAssertEqual(
        kirino_apple_worker_receive(worker, KIRINO_MEDIA_VIDEO, offer.sequence, &raw),
        KIRINO_OK)
      if let raw {
        let delivered = try XCTUnwrap(kirino_apple_media_view(raw)).pointee
        XCTAssertEqual(delivered.video_sample_serial, offer.media.video_sample_serial)
        XCTAssertEqual(delivered.video_frame_serial, offer.media.video_frame_serial)
        XCTAssertEqual(delivered.video_output_index, offer.media.video_output_index)
        restored.append(
          CMSampleBufferGetPresentationTimeStamp(kirino_apple_media_sample(raw)!))
        kirino_apple_media_release(raw)
      }
      for _ in 0..<20000 {
        var media: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &media)
        if let media {
          XCTAssertEqual(kirino_apple_media_view(media)!.pointee.kind, KIRINO_MEDIA_VIDEO)
          restored.append(
            CMSampleBufferGetPresentationTimeStamp(kirino_apple_media_sample(media)!))
          kirino_apple_media_release(media)
        }
        if status == KIRINO_END { break }
      }
      XCTAssertEqual(restored, reference)
    }
  }
  func testLargeFragmentedVideoUnderBytePressurePreservesCompleteAudio() async throws {
    let path = "fixtures/compressed-budget-video.ts"
    let reference = try await native(path: path) { worker in
      var audio: [CMTime] = []
      var ended = false
      for _ in 0..<20000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        if let raw {
          if kirino_apple_media_view(raw)!.pointee.kind == KIRINO_MEDIA_AUDIO {
            audio.append(
              CMSampleBufferGetPresentationTimeStamp(
                kirino_apple_media_sample(raw)!))
          }
          kirino_apple_media_release(raw)
        }
        if status == KIRINO_END {
          ended = true
          break
        }
        XCTAssertTrue(status == KIRINO_OK || status == KIRINO_AGAIN)
      }
      XCTAssertTrue(ended)
      return audio
    }
    XCTAssertGreaterThan(reference.count, 40)
    try await native(path: path, videoPacketBytes: 16 * 1024 * 1024) { worker in
      var demand = KirinoAppleDemand(audio: true, video: false, position: KirinoTime())
      var actual: [CMTime] = []
      var final = KirinoAppleStepView()
      for _ in 0..<20000 {
        let status = kirino_apple_worker_step(worker, &demand, &final)
        guard status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END else {
          XCTFail("large video assembly terminated audio: \(status.rawValue)")
          break
        }
        if final.audio.available {
          var raw: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(
              worker, KIRINO_MEDIA_AUDIO, final.audio.sequence, &raw), KIRINO_OK)
          let media = try XCTUnwrap(raw)
          actual.append(
            CMSampleBufferGetPresentationTimeStamp(
              kirino_apple_media_sample(media)!))
          kirino_apple_media_release(media)
        }
        XCTAssertLessThanOrEqual(final.peak_video_packet_bytes, 16 * 1024 * 1024)
        XCTAssertLessThanOrEqual(final.peak_audio_packet_bytes, 8 * 1024 * 1024)
        if final.audio_drained { break }
      }
      XCTAssertTrue(final.audio_drained)
      XCTAssertEqual(actual, reference)
      XCTAssertGreaterThan(final.video_overflows, 0)
      demand.audio = false
      demand.video = true
      var displayedOffers = 0
      var ended = false
      for _ in 0..<20000 {
        let status = kirino_apple_worker_step(worker, &demand, &final)
        if final.video.available {
          var raw: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(
              worker, KIRINO_MEDIA_VIDEO, final.video.sequence, &raw), KIRINO_OK)
          if let raw {
            kirino_apple_media_release(raw)
            displayedOffers += 1
          }
        }
        if status == KIRINO_END {
          ended = true
          break
        }
        XCTAssertTrue(status == KIRINO_OK || status == KIRINO_AGAIN)
      }
      XCTAssertTrue(ended)
      XCTAssertGreaterThan(displayedOffers, 0)
    }
  }
  func testUnchangedPMTPreservesUnavailableAudioSelection() async throws {
    try await native(recoveryMilliseconds: 10, path: "acceptance/pmt_caption.ts") { worker in
      let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
      defer { kirino_media_catalog_release(catalog) }
      var command = KirinoAudioSelectionCommand()
      command.source = kirino_media_catalog_view(catalog)!.pointee.source
      command.mode = KIRINO_SELECT_DISABLED
      command.revision = 6
      var result = KirinoSelectionResult()
      XCTAssertEqual(kirino_apple_worker_select_audio(worker, &command, &result), KIRINO_OK)
      command.mode = KIRINO_SELECT_AUTOMATIC
      command.revision = 7
      command.position = KirinoTime(value: 9999, timescale: 1, epoch: 0, valid: true)
      XCTAssertEqual(kirino_apple_worker_select_audio(worker, &command, &result), KIRINO_OK)
      Thread.sleep(forTimeInterval: 0.02)
      var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
      var view = KirinoAppleStepView()
      _ = kirino_apple_worker_step(worker, &demand, &view)
      kirino_apple_worker_audio_selection(worker, &result)
      XCTAssertEqual(result.reason, KIRINO_SELECTION_ALIGNMENT_LIMIT)
      let before = result
      for _ in 0..<20000 {
        var media: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &media)
        if let media { kirino_apple_media_release(media) }
        if status == KIRINO_END { break }
      }
      kirino_apple_worker_audio_selection(worker, &result)
      XCTAssertEqual(result.source.value, before.source.value)
      XCTAssertEqual(result.requested_revision, before.requested_revision)
      XCTAssertEqual(result.applied_revision, before.applied_revision)
      XCTAssertEqual(result.media_revision, before.media_revision)
      XCTAssertEqual(result.state, before.state)
      XCTAssertEqual(result.reason, before.reason)
      XCTAssertEqual(result.applied_track.value, before.applied_track.value)
    }
  }

  func testVideoBackpressureAcrossPMTOverflowPreservesCompleteAudio() async throws {
    let reference = try await native(path: "acceptance/pmt.ts") { worker in
      var pts: [CMTime] = []
      for _ in 0..<20000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        if let raw {
          if kirino_apple_media_view(raw)!.pointee.kind == KIRINO_MEDIA_AUDIO {
            pts.append(CMSampleBufferGetPresentationTimeStamp(kirino_apple_media_sample(raw)!))
          }
          kirino_apple_media_release(raw)
        }
        if status == KIRINO_END { break }
      }
      return pts
    }
    XCTAssertGreaterThan(reference.count, 100)
    try await native(packetCount: 64, path: "acceptance/pmt.ts") { worker in
      var demand = KirinoAppleDemand(audio: true, video: false, position: KirinoTime())
      var actual: [CMTime] = []
      var final = KirinoAppleStepView()
      for _ in 0..<20000 {
        let status = kirino_apple_worker_step(worker, &demand, &final)
        guard status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END else {
          XCTFail("video backpressure terminated audio: \(status.rawValue)")
          break
        }
        if final.audio.available {
          var raw: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(
              worker, KIRINO_MEDIA_AUDIO,
              final.audio.sequence, &raw), KIRINO_OK)
          let media = try XCTUnwrap(raw)
          actual.append(CMSampleBufferGetPresentationTimeStamp(kirino_apple_media_sample(media)!))
          kirino_apple_media_release(media)
        }
        if final.audio_drained { break }
      }
      XCTAssertTrue(final.audio_drained)
      XCTAssertGreaterThan(final.video_overflows, 0)
      XCTAssertLessThanOrEqual(final.peak_video_packet_count, 64)
      XCTAssertEqual(actual, reference)
    }
  }

  func testTinyVideoPacketBudgetRecoversOnlyVideoAndPreservesAAC() async throws {
    try await native(packetCount: 2, recoveryMilliseconds: 10) { worker in
      var demand = KirinoAppleDemand(
        audio: true, video: true,
        position: KirinoTime(value: 2, timescale: 1, epoch: 0, valid: true))
      var audioPTS: [CMTime] = []
      var final = KirinoAppleStepView()
      var delayed = false
      for _ in 0..<20000 {
        let status = kirino_apple_worker_step(worker, &demand, &final)
        guard status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END else {
          XCTFail(
            "unexpected native status \(status.rawValue), AAC=\(audioPTS.count), overflow=\(final.video_overflows)"
          )
          break
        }
        if final.audio.available {
          var raw: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(
              worker, KIRINO_MEDIA_AUDIO, final.audio.sequence, &raw), KIRINO_OK)
          let media = try XCTUnwrap(raw)
          XCTAssertEqual(kirino_apple_media_view(media)!.pointee.audio_revision, 0)
          audioPTS.append(
            CMSampleBufferGetPresentationTimeStamp(kirino_apple_media_sample(media)!))
          kirino_apple_media_release(media)
        }
        if final.video_overflows > 0 && !delayed {
          delayed = true
          Thread.sleep(forTimeInterval: 0.02)
        }
        XCTAssertLessThanOrEqual(final.peak_video_packet_count, 2)
        XCTAssertLessThanOrEqual(final.peak_audio_packet_count, 2)
        if final.audio_drained { break }
      }
      XCTAssertGreaterThan(final.video_overflows, 0)
      XCTAssertGreaterThan(final.video_recovery_limits, 0)
      XCTAssertGreaterThan(final.discarded_video_offers, 0)
      XCTAssertEqual(audioPTS.count, 95)
      XCTAssertEqual(Set(audioPTS.map { CMTimeGetSeconds($0) }).count, 95)
      var audio = KirinoSelectionResult()
      var video = KirinoSelectionResult()
      kirino_apple_worker_audio_selection(worker, &audio)
      kirino_apple_worker_video_selection(worker, &video)
      XCTAssertEqual(audio.media_revision, 0)
      XCTAssertGreaterThan(video.media_revision, 0)
      XCTAssertEqual(video.state, KIRINO_SELECTION_AVAILABLE)
    }
  }
}
