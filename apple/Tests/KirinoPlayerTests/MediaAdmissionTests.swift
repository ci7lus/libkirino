// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest

@testable import KirinoPlayer

final class MediaAdmissionTests: XCTestCase {
  private func key(_ kind: PlaybackTrack.Kind, _ sequence: UInt64, epoch: UInt64 = 1)
    -> MediaDeliveryKey
  {
    MediaDeliveryKey(generation: 1, epoch: epoch, revision: 0, sequence: sequence, kind: kind)
  }
  func testIssuedGrantsRemainChargedAcrossSnapshotsAndKinds() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 64))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let video = try XCTUnwrap(ledger.reserve(key(.video, 1), bytes: 32 / 2))
    let second = try XCTUnwrap(ledger.reserve(key(.video, 2), bytes: 16))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    XCTAssertNil(ledger.reserve(key(.video, 3), bytes: 1))
    let audio = try XCTUnwrap(ledger.reserve(key(.audio, 4), bytes: 16))
    XCTAssertEqual(ledger.bytes, 48)
    video.release()
    video.release()
    XCTAssertEqual(ledger.bytes, 32)
    second.release()
    audio.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testEpochInvalidatesCreditsBeforeNewOffersAndStaleReleaseIsHarmless() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let old = try XCTUnwrap(ledger.reserve(key(.audio, 1), bytes: 16))
    ledger.accept(generation: 1, epoch: 2, audio: 0, video: 0)
    XCTAssertEqual(ledger.bytes, 0)
    XCTAssertNil(ledger.reserve(key(.audio, 2), bytes: 16))
    let new = try XCTUnwrap(ledger.reserve(key(.audio, 3, epoch: 2), bytes: 16))
    old.release()
    XCTAssertEqual(ledger.bytes, 16)
    new.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testHistoryTransferReturnsStagingWhileRetainingSameMedia() throws {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let ledger = MediaAdmission(limits: limits)
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let token = try XCTUnwrap(ledger.reserve(key(.audio, 1), bytes: 8192))
    let media = OwnedMedia(
      sample: try SyntheticSamples.audio(at: .zero), kind: .audio, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: 8192, staging: token)
    var pending = PendingMedia(limits: limits)
    var history = OutputHistory(maxFrames: 256, maxBytes: 64 * 1024 * 1024)
    pending.append(media)
    XCTAssertEqual(ledger.bytes, 8192)
    XCTAssertTrue(pending.remove(media))
    history.append(media)
    XCTAssertEqual(ledger.bytes, 0)
    XCTAssertTrue(history.samples.first === media)
    let next = try XCTUnwrap(ledger.reserve(key(.audio, 2), bytes: 16384))
    next.release()
  }
  func testFrozenFrameSharesTheVideoHistoryAllowance() throws {
    let video = OwnedMedia(
      sample: try SyntheticSamples.video(at: .zero), kind: .video, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: 8192)
    var history = OutputHistory(maxFrames: 4, maxBytes: 16384)
    history.reserveFrozenVideo(bytes: 8192)
    guard case .available = history.admission(video) else {
      return XCTFail("one new video must fit")
    }
    history.append(video)
    guard case .full = history.admission(video) else {
      return XCTFail("frozen and queued video fill the lane")
    }
    XCTAssertEqual(history.bytes, 16384)
    XCTAssertEqual(history.peakBytes, 16384)
    history.reserveFrozenVideo(bytes: 0)
    guard case .available = history.admission(video) else {
      return XCTFail("display transition releases frozen credit")
    }
  }

  func testFullVideoHistoryLeavesIndependentPCMAndGainCapacity() throws {
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: .zero), kind: .audio, trackID: .fixture(101),
      nativeEpoch: 1, formatID: 1, bytes: 8192)
    let budget = audio.bytes + audio.audioCopyBytes
    let video = OwnedMedia(
      sample: try SyntheticSamples.video(at: .zero), kind: .video, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: budget)
    var history = OutputHistory(maxFrames: 1, maxBytes: budget)
    history.append(video)
    guard case .full = history.admission(video) else { return XCTFail("video must be full") }
    guard case .available = history.admission(audio) else {
      return XCTFail("PCM capacity belongs to audio")
    }
    history.append(audio)
    XCTAssertEqual(history.bytes, 2 * budget)
  }
}
