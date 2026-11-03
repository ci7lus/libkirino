// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

private final class RateRecordingSynchronizer: AVSampleBufferRenderSynchronizer {
  struct Request {
    let rate: Float
    let time: CMTime
  }
  private let lock = NSLock()
  private var recorded: [Request] = []

  var requests: [Request] { lock.withLock { recorded } }

  override func setRate(_ rate: Float, time: CMTime) {
    lock.withLock { recorded.append(Request(rate: rate, time: time)) }
    super.setRate(rate, time: time)
  }
}

@OutputActor final class AppleRendererRateTests: XCTestCase {
  func testRepeatedUnanchoredRateReachesNativeSynchronizerOnce() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)

    backend.setRate(1, at: .invalid)
    backend.setRate(1, at: .invalid)
    backend.setRate(1, at: .invalid)

    XCTAssertEqual(native.requests.map(\.rate), [1])
    XCTAssertEqual(CMTimebaseGetRate(native.timebase), 1)
    XCTAssertFalse(backend.audio.isMuted)
  }

  func testInitialZeroSkipsNativeSetterButStillAppliesPausedMute() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    backend.setVolume(0.5, muted: false)
    backend.audio.isMuted = false

    backend.setRate(0, at: .invalid)

    XCTAssertTrue(native.requests.isEmpty)
    XCTAssertTrue(backend.audio.isMuted)
    XCTAssertEqual(backend.audio.audioTimePitchAlgorithm, .varispeed)
  }

  func testNumericAnchorsAlwaysReachNativeSynchronizerAtEqualRate() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    let anchor = CMTime(value: 7, timescale: 1)

    backend.setRate(0, at: anchor)
    backend.setRate(0, at: anchor)
    backend.setRate(1, at: anchor)
    backend.setRate(1, at: anchor)

    XCTAssertEqual(native.requests.map(\.rate), [0, 0, 1, 1])
    XCTAssertEqual(native.requests.map(\.time), [anchor, anchor, anchor, anchor])
  }

  func testExternalNativeStopDoesNotSuppressRestart() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    backend.setRate(1, at: .invalid)

    native.rate = 0
    let beforeRestart = native.requests.count
    backend.setRate(1, at: .invalid)

    XCTAssertEqual(native.requests.count, beforeRestart + 1)
    XCTAssertEqual(native.requests.last?.rate, 1)
    XCTAssertEqual(CMTimebaseGetRate(native.timebase), 1)
  }

  func testMatchingNativeRateStillUpdatesRunningAndMuteIntent() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    native.rate = 1
    let beforeRequest = native.requests.count
    XCTAssertTrue(backend.audio.isMuted)

    backend.setRate(1, at: .invalid)

    XCTAssertEqual(native.requests.count, beforeRequest)
    XCTAssertFalse(backend.audio.isMuted)
    backend.setVolume(0.5, muted: true)
    backend.setRate(1, at: .invalid)
    XCTAssertTrue(backend.audio.isMuted)
    XCTAssertEqual(native.requests.count, beforeRequest)
  }

  func testFloatEquivalentRatesKeepDoubleBasedPitchPolicy() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    let nearUnity = Double(1).nextUp
    XCTAssertNotEqual(nearUnity, 1)
    XCTAssertEqual(Float(nearUnity), 1)

    backend.setRate(1, at: .invalid)
    XCTAssertEqual(backend.audio.audioTimePitchAlgorithm, .varispeed)
    backend.setRate(nearUnity, at: .invalid)
    XCTAssertEqual(backend.audio.audioTimePitchAlgorithm, .spectral)
    backend.setRate(1, at: .invalid)
    XCTAssertEqual(backend.audio.audioTimePitchAlgorithm, .varispeed)
    XCTAssertEqual(native.requests.map(\.rate), [1])
  }

  func testPauseResumeAndChangedRatesPreserveUserMute() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    backend.setRate(1, at: .invalid)
    XCTAssertFalse(backend.audio.isMuted)
    backend.setRate(0, at: .invalid)
    XCTAssertTrue(backend.audio.isMuted)
    backend.setVolume(0.5, muted: false)
    XCTAssertTrue(backend.audio.isMuted)
    backend.setRate(1, at: .invalid)
    XCTAssertFalse(backend.audio.isMuted)
    backend.setVolume(0.5, muted: true)
    backend.setRate(0.5, at: .invalid)
    backend.setRate(0.5, at: .invalid)
    XCTAssertTrue(backend.audio.isMuted)
    XCTAssertEqual(backend.audio.audioTimePitchAlgorithm, .spectral)
    XCTAssertEqual(native.requests.map(\.rate), [1, 0, 1, 0.5])
  }

  func testFullFlushForwardsZeroAnchorAndAllowsRestart() async {
    let surface = await VideoSurface()
    let native = RateRecordingSynchronizer()
    let backend = AppleRendererBackend(video: surface.renderer, synchronizer: native)
    backend.setRate(1, at: .invalid)
    let anchor = CMTime(value: 5, timescale: 1)

    let flushed = await backend.flush(at: anchor)

    XCTAssertTrue(flushed)
    guard flushed else { return }
    XCTAssertEqual(native.requests.map(\.rate), [1, 0])
    XCTAssertEqual(native.requests.last?.time, anchor)
    XCTAssertEqual(CMTimebaseGetRate(native.timebase), 0)
    backend.setRate(1, at: .invalid)
    backend.setRate(1, at: .invalid)
    XCTAssertEqual(native.requests.map(\.rate), [1, 0, 1])
    XCTAssertEqual(CMTimebaseGetRate(native.timebase), 1)
  }
}
