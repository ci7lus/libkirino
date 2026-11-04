// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecordingStartTests: XCTestCase, @unchecked Sendable {
  func testDegradedRetainsDateAndClearsBothBounds() {
    var v = KirinoRecordingOriginView()
    v.estimated_utc = KirinoTime(value: 881, timescale: 10, epoch: 0, valid: true)
    v.state = KIRINO_RECORDING_ORIGIN_ESTIMATED
    v.reliability = KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED
    v.precision = KIRINO_RECORDING_PRECISION_DEGRADED
    v.reason = KIRINO_RECORDING_REASON_CONTINUITY_LOST
    let value = RecordingStartInformation(v)
    XCTAssertEqual(value.estimatedDate!.timeIntervalSince1970, 88.1, accuracy: 0.000001)
    XCTAssertNil(value.lowerBound)
    XCTAssertNil(value.upperBound)
    XCTAssertEqual(value.precision, .degraded)
  }
  func testReliabilityConversion() {
    let cases: [(KirinoRecordingOriginReliability, RecordingStartInformation.Reliability)] = [
      (KIRINO_RECORDING_RELIABILITY_NONE, .none),
      (KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED, .headVerified),
      (KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED, .continuityAssumed),
      (KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED, .continuityContradicted),
    ]
    for (native, expected) in cases {
      var v = KirinoRecordingOriginView()
      v.reliability = native
      XCTAssertEqual(RecordingStartInformation(v).reliability, expected)
    }
    var v = KirinoRecordingOriginView()
    v.reliability = KirinoRecordingOriginReliability(rawValue: 99)
    XCTAssertEqual(RecordingStartInformation(v).reliability, .continuityContradicted)
  }
  func testAssumedContinuityPolicy() {
    func time(duration: Int64? = nil, discontinuous: Bool = false) -> RecordingTimeInformation {
      var n = KirinoRecordingTimeInfo()
      if let duration {
        n.duration = KirinoTime(value: duration, timescale: 1, epoch: 0, valid: true)
      }
      n.media_timeline_discontinuous = discontinuous
      return RecordingTimeInformation(n)
    }
    func make(
      transport: MediaTransport = .ts, isLive: Bool = false, isDVR: Bool = false,
      finite: Bool = true,
      hasDVRClock: Bool = false, isHTTP: Bool = false, time: RecordingTimeInformation? = nil
    ) -> AssumedContinuityPolicy {
      .make(
        transport: transport, isLive: isLive, isDVR: isDVR, finite: finite,
        hasDVRClock: hasDVRClock,
        isHTTP: isHTTP, time: time)
    }
    XCTAssertTrue(make().enabled)
    XCTAssertNil(make().elapsedLimit)
    XCTAssertFalse(make(isLive: true).enabled)
    XCTAssertFalse(make(isDVR: true).enabled)
    XCTAssertFalse(make(hasDVRClock: true).enabled)
    XCTAssertTrue(make(transport: .mmt).enabled)
    XCTAssertNil(make(transport: .mmt).elapsedLimit)
    XCTAssertFalse(make(transport: .mmt, isHTTP: true).enabled)
    XCTAssertFalse(make(transport: .mmt, isLive: true).enabled)
    XCTAssertFalse(make(transport: .mmt, isDVR: true).enabled)
    XCTAssertFalse(make(transport: .mmt, hasDVRClock: true).enabled)
    XCTAssertFalse(make(transport: .mmt, finite: false).enabled)
    XCTAssertFalse(make(transport: .mmt, time: time(discontinuous: true)).enabled)
    XCTAssertFalse(make(finite: false).enabled)
    XCTAssertFalse(make(time: time(discontinuous: true)).enabled)
    let withDuration = make(time: time(duration: 90))
    XCTAssertTrue(withDuration.enabled)
    XCTAssertEqual(withDuration.elapsedLimit, PlaybackTime(value: 90, timescale: 1))
    XCTAssertEqual(
      AssumedContinuityPolicy.disabled, AssumedContinuityPolicy(enabled: false, elapsedLimit: nil))
  }
  func testPrepareSeedsOriginBeforeEarlySeek() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let fixture = root.appendingPathComponent(".local/fixtures/mpeg2-mono.ts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "fixture missing")
    let source = try PreparedSource(PlaybackSourceContext(.file(fixture)))
    let first = try await source.open(purpose: .prepare)
    var config = KirinoAppleWorkerConfig()
    let firstMedia = try OpenedMediaInput(raw: first, prepared: source, config: &config)
    var raw: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    var failure = KirinoAppleFailureDetail()
    XCTAssertEqual(firstMedia.consume(worker: &raw, report: &report, failure: &failure), KIRINO_OK)
    let worker = try XCTUnwrap(raw)
    defer { kirino_apple_worker_destroy(worker) }
    var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
    var steps = 0
    var audio = false
    var video = false
    while steps < 10000 && !(audio && video) {
      steps += 1
      var step = KirinoAppleStepView()
      let status = kirino_apple_worker_step(worker, &demand, &step)
      audio = audio || step.audio.available
      video = video || step.video.available
      for offer in [step.audio, step.video] where offer.available {
        var media: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media), KIRINO_OK)
        kirino_apple_media_release(media)
      }
      if status != KIRINO_OK && status != KIRINO_AGAIN {
        XCTFail("worker status \(status)")
        break
      }
    }
    var view = KirinoRecordingOriginView()
    kirino_analysis_query_recording_origin(firstMedia.analysis.handle, &view)
    let diag =
      "steps=\(steps) audio=\(audio) video=\(video) state=\(view.state) reason=\(view.reason) head_coverage=\(view.head_coverage) media_origin_valid=\(view.media_origin.valid)"
    let origin = try XCTUnwrap(NativeRecordingOrigin(analysis: firstMedia.analysis.handle), diag)
    XCTAssertTrue(audio && video, diag)
    XCTAssertNotNil(origin.information.mediaOrigin, diag)
    XCTAssertTrue(source.adoptRecordingOrigin(origin, connection: first.connection))
    first.driver.cancel()
    await first.driver.join()
    let second = try await source.open(purpose: .recordingSeek)
    let analysis = try source.mediaAnalysis(for: second, transport: .ts)
    let seeded = try XCTUnwrap(NativeRecordingOrigin(analysis: analysis.handle))
    XCTAssertNotNil(seeded.information.mediaOrigin)
    XCTAssertEqual(seeded.information.originIdentity, origin.information.originIdentity)
    XCTAssertEqual(seeded.information.mediaOrigin, origin.information.mediaOrigin)
    second.driver.cancel()
    await second.driver.join()
  }
  func testMMTMediaAnalysisSeedsOnlyLocalInput() async throws {
    let fixture = MMTPlaybackTests.fixtureURL
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    // Local seeds stay private until the playback parser confirms the selected service.
    let source = try PreparedSource(PlaybackSourceContext(.file(fixture)))
    let head = try await MMTPlaybackTests.adoptHeadOrigin(source, wallLimit: 20)
    XCTAssertNotNil(head.information.mediaOrigin)
    let second = try await source.open(purpose: .recordingSeek)
    var config = KirinoAppleWorkerConfig()
    let media = try OpenedMediaInput(raw: second, prepared: source, config: &config)
    XCTAssertNil(NativeRecordingOrigin(analysis: media.analysis.handle)?.information.mediaOrigin)
    var worker: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    var failure = KirinoAppleFailureDetail()
    XCTAssertEqual(media.consume(worker: &worker, report: &report, failure: &failure), KIRINO_OK)
    defer { kirino_apple_worker_destroy(worker) }
    var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
    let deadline = Date().addingTimeInterval(20)
    while Date() < deadline
      && NativeRecordingOrigin(analysis: media.analysis.handle)?.information.mediaOrigin == nil
    {
      var step = KirinoAppleStepView()
      let status = kirino_apple_worker_step(worker, &demand, &step)
      for offer in [step.audio, step.video] where offer.available {
        var offered: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &offered), KIRINO_OK
        )
        kirino_apple_media_release(offered)
      }
      if status != KIRINO_OK && status != KIRINO_AGAIN {
        XCTFail("worker status \(status)")
        break
      }
    }
    let seeded = try XCTUnwrap(NativeRecordingOrigin(analysis: media.analysis.handle))
    XCTAssertNotNil(seeded.information.mediaOrigin)
    XCTAssertEqual(seeded.information.originIdentity, head.information.originIdentity)
    XCTAssertEqual(seeded.information.continuityIdentity, head.information.continuityIdentity)
    second.driver.cancel()
    await second.driver.join()
    // (b) HTTP MMT: the seek analysis is not seeded.
    let handle = try FileHandle(forReadingFrom: fixture.resolvingSymlinksInPath())
    defer { try? handle.close() }
    let body = try XCTUnwrap(try handle.read(upToCount: 4 << 20))
    let server = try HTTPFixtureServer(.range, body: body)
    defer { server.stop() }
    let remote = try PreparedSource(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let remoteHead = try await MMTPlaybackTests.adoptHeadOrigin(remote, wallLimit: 0)
    let remoteSeek = try await remote.open(purpose: .recordingSeek)
    let remoteAnalysis = try remote.mediaAnalysis(for: remoteSeek, transport: .mmt)
    let remoteOrigin = try XCTUnwrap(NativeRecordingOrigin(analysis: remoteAnalysis.handle))
    // An unseeded second analysis of the same source starts a new origin identity.
    XCTAssertNotEqual(
      remoteOrigin.information.originIdentity, remoteHead.information.originIdentity)
    XCTAssertNotEqual(
      remoteOrigin.information.continuityIdentity, remoteHead.information.continuityIdentity)
    remoteSeek.driver.cancel()
    await remoteSeek.driver.join()
  }
  func testOriginSurvivesReopenButRejectsOldConnection() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let source = try PreparedSource(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/mpeg2-mono.ts"))))
    let first = try await source.open(purpose: .prepare)
    var config = KirinoAppleWorkerConfig()
    let firstMedia = try OpenedMediaInput(raw: first, prepared: source, config: &config)
    let origin = try XCTUnwrap(NativeRecordingOrigin(analysis: firstMedia.analysis.handle))
    XCTAssertTrue(source.adoptRecordingOrigin(origin, connection: first.connection))
    first.driver.cancel()
    await first.driver.join()
    let second = try await source.open(purpose: .recordingSeek)
    XCTAssertFalse(source.adoptRecordingOrigin(origin, connection: first.connection))
    let secondMedia = try OpenedMediaInput(raw: second, prepared: source, config: &config)
    XCTAssertEqual(
      NativeRecordingOrigin(analysis: secondMedia.analysis.handle)?.information.originIdentity,
      origin.information.originIdentity)
    second.driver.cancel()
    await second.driver.join()
  }
  func testByteSeekStartUsesDecodedSample() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let driver = FileInput(url: root.appendingPathComponent(".local/acceptance/byte-seek-vbr.ts"))
    let info = try await driver.open()
    let native = try NativeInput(driver)
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    config.demux.selection = PlaybackServiceSelector.ts(serviceID: 1).native
    config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
    config.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
    let requested = try XCTUnwrap(info.length) / 2
    config.seek_target.physical_byte = requested
    var raw: OpaquePointer?
    XCTAssertEqual(openTestMediaWorker(&source, &config, &raw), KIRINO_OK)
    let worker = try XCTUnwrap(raw)
    defer { kirino_apple_worker_destroy(worker) }
    var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
    var found = false
    for _ in 0..<10000 {
      var step = KirinoAppleStepView()
      let status = kirino_apple_worker_step(worker, &demand, &step)
      if step.seek_start.kind == KIRINO_APPLE_SEEK_SAMPLE {
        XCTAssertGreaterThanOrEqual(
          step.seek_start.source_position.physical_offset, Int64(requested))
        XCTAssertTrue(step.seek_start.pts.valid)
        found = true
        break
      }
      for offer in [step.audio, step.video] where offer.available {
        var media: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media), KIRINO_OK)
        kirino_apple_media_release(media)
      }
      if status != KIRINO_OK && status != KIRINO_AGAIN {
        XCTFail("byte seek status \(status)")
        break
      }
    }
    XCTAssertTrue(found)
    driver.cancel()
    await driver.join()
  }

}
