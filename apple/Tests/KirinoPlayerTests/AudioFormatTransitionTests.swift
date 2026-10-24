// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import XCTest

@testable import KirinoPlayer

final class AudioFormatTransitionTests: XCTestCase, @unchecked Sendable {
  private static func sample(
    channels: UInt32, at seconds: Int64, layout: AudioChannelLayoutTag? = nil
  ) throws -> CMSampleBuffer {
    let source = try AudioGainTests.pcm(
      Array(repeating: Float(0), count: Int(channels) * 4800),
      flags: kAudioFormatFlagIsFloat, bits: 32, channels: channels,
      layoutTag: layout
        ?? (channels == 6
          ? kAudioChannelLayoutTag_MPEG_5_1_A
          : channels == 2 ? kAudioChannelLayoutTag_Stereo : kAudioChannelLayoutTag_Mono))
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 48000),
      presentationTimeStamp: CMTime(value: seconds, timescale: 1), decodeTimeStamp: .invalid)
    var result: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateCopyWithNewTiming(
        allocator: nil, sampleBuffer: source, sampleTimingEntryCount: 1,
        sampleTimingArray: &timing, sampleBufferOut: &result), noErr)
    return try XCTUnwrap(result)
  }
  @OutputActor private func backend(
    flush: (@OutputActor (CMTime, @escaping @Sendable (Bool) -> Void) -> Void)? = nil
  ) async -> AppleRendererBackend {
    let surface = await MainActor.run { VideoSurface() }
    let backend = AppleRendererBackend(video: surface.renderer, flushAudioFromSourceTime: flush)
    backend.setVolume(1, muted: true)
    await setTime(0, backend: backend)
    return backend
  }
  @OutputActor private func setTime(_ seconds: Int64, backend: AppleRendererBackend) async {
    let target = CMTime(value: seconds, timescale: 1)
    backend.setRate(0, at: target)
    for _ in 0..<1000 {
      if CMTimeCompare(backend.currentTime, target) == 0 { return }
      try? await Task.sleep(for: .milliseconds(1))
    }
    XCTFail("Synchronizer did not reach fixed test time")
  }
  @OutputActor private func audioRenderers(_ backend: AppleRendererBackend)
    -> [AVSampleBufferAudioRenderer]
  {
    backend.synchronizer.renderers.compactMap { $0 as? AVSampleBufferAudioRenderer }
  }
  @OutputActor func testFutureFormatWaitsForFlushWithoutReplacingRenderer() async throws {
    let backend = await backend()
    defer { backend.flushAudio() }
    let renderer = backend.audio
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 1, at: 10)), .accepted)
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 1, at: 11)), .accepted)
    let surround = try Self.sample(channels: 6, at: 12)
    XCTAssertEqual(backend.enqueueAudio(surround), .backpressure)
    XCTAssertEqual(backend.enqueueAudio(surround), .backpressure)
    XCTAssertTrue(backend.audio === renderer)
    XCTAssertEqual(audioRenderers(backend).count, 1)
    var result = EnqueueResult.backpressure
    for _ in 0..<2000 where result == .backpressure {
      try await Task.sleep(for: .milliseconds(1))
      result = backend.enqueueAudio(surround)
    }
    XCTAssertEqual(result, .accepted)
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 6, at: 13)), .accepted)
    XCTAssertTrue(backend.audio === renderer)
    XCTAssertEqual(audioRenderers(backend).count, 1)
  }
  @OutputActor func testFalseCompletionContinuesOnceAndSameFormatDoesNotFlushAgain() async throws {
    var completions: [@Sendable (Bool) -> Void] = []
    var times: [CMTime] = []
    let backend = await backend { time, done in
      times.append(time)
      completions.append(done)
    }
    defer { backend.flushAudio() }
    let mono = try Self.sample(channels: 1, at: 10)
    let surround = try Self.sample(channels: 6, at: 11)
    XCTAssertEqual(backend.enqueueAudio(mono), .accepted)
    XCTAssertEqual(backend.enqueueAudio(surround), .backpressure)
    XCTAssertEqual(backend.enqueueAudio(surround), .backpressure)
    XCTAssertEqual(times, [CMTime(value: 11, timescale: 1)])
    completions[0](false)
    for _ in 0..<100 { await Task.yield() }
    XCTAssertEqual(backend.enqueueAudio(surround), .accepted)
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 6, at: 12)), .accepted)
    XCTAssertEqual(completions.count, 1)
  }
  @OutputActor func testExplicitFlushInvalidatesLateCompletionForNewSource() async throws {
    var completions: [@Sendable (Bool) -> Void] = []
    let backend = await backend { _, done in completions.append(done) }
    defer { backend.flushAudio() }
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 1, at: 10)), .accepted)
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 6, at: 11)), .backpressure)
    backend.flushAudio()
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 2, at: 20)), .accepted)
    let next = try Self.sample(channels: 6, at: 21)
    XCTAssertEqual(backend.enqueueAudio(next), .backpressure)
    XCTAssertEqual(completions.count, 2)
    completions[0](true)
    for _ in 0..<100 { await Task.yield() }
    XCTAssertEqual(backend.enqueueAudio(next), .backpressure)
    completions[1](true)
    for _ in 0..<100 { await Task.yield() }
    XCTAssertEqual(backend.enqueueAudio(next), .accepted)
    XCTAssertEqual(completions.count, 2)
  }
  @OutputActor func testGlobalFlushInvalidatesPendingFormatAndLateCompletion() async throws {
    var completions: [@Sendable (Bool) -> Void] = []
    let backend = await backend { _, done in completions.append(done) }
    defer { backend.flushAudio() }
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 1, at: 10)), .accepted)
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 6, at: 11)), .backpressure)
    let flushed = await backend.flush(at: .zero)
    XCTAssertTrue(flushed)
    completions[0](true)
    for _ in 0..<100 { await Task.yield() }
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 2, at: 1)), .accepted)
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 2, at: 2)), .accepted)
    XCTAssertEqual(completions.count, 1)
  }
  @OutputActor func testLayoutChangeWithSameChannelCountRequiresTransition() async throws {
    var completions: [@Sendable (Bool) -> Void] = []
    let backend = await backend { _, done in completions.append(done) }
    defer { backend.flushAudio() }
    XCTAssertEqual(backend.enqueueAudio(try Self.sample(channels: 6, at: 10)), .accepted)
    let next = try Self.sample(channels: 6, at: 11, layout: kAudioChannelLayoutTag_MPEG_5_1_B)
    XCTAssertEqual(backend.enqueueAudio(next), .backpressure)
    XCTAssertEqual(completions.count, 1)
    completions[0](true)
    for _ in 0..<100 { await Task.yield() }
    XCTAssertEqual(backend.enqueueAudio(next), .accepted)
    XCTAssertEqual(
      backend.enqueueAudio(
        try Self.sample(
          channels: 6, at: 12,
          layout: kAudioChannelLayoutTag_MPEG_5_1_B)), .accepted)
    XCTAssertEqual(completions.count, 1)
  }
}
