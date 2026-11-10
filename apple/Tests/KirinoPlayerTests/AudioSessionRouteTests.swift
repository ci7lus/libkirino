// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

@MainActor final class AudioSessionRouteTests: XCTestCase {
  private func wait(_ predicate: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(2)
    while !(await predicate()), ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(await predicate())
  }
  private func observer(policy: AudioInterruptionPolicy = .manual) async throws
    -> (PlaybackSession, FakeAudioSession, AudioSessionObservation, AppleOutput, FakeOutput)
  {
    let backend = await OutputActor.run {
      let value = FakeOutput()
      value.autoComplete = true
      return value
    }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { FakeMediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    try await session.play()
    let audio = FakeAudioSession()
    let observer = AudioSessionObservation(
      session: session, audioSession: audio, policy: policy)
    observer.startObserving()
    try await wait { audio.observerCount == 1 && audio.routeObserverCount == 1 }
    return (session, audio, observer, output, backend)
  }
  private func route(_ revision: UInt64 = 1, channels: Int = 2, port: String = "Headphones")
    -> AudioRouteSnapshot
  {
    AudioRouteSnapshot(
      revision: revision, reason: 2, outputPorts: [port], previousOutputPorts: ["Speaker"],
      outputChannels: channels, sampleRate: 48000, spatialAudioEnabled: false)
  }
  func testMultichannelDeclarationIsIdempotentAndRetriesAfterFailure() async throws {
    let (session, audio, observer, _, _) = try await observer()
    try observer.configureMultichannel(true)
    try observer.configureMultichannel(true)
    XCTAssertEqual(audio.multichannelWrites, 1)
    XCTAssertTrue(audio.supportsMultichannelContent)
    audio.supportsMultichannelContent = false
    audio.failNextDeclaration = true
    XCTAssertThrowsError(try observer.configureMultichannel(true))
    XCTAssertEqual(observer.multichannelDeclaration, .failed)
    try observer.configureMultichannel(true)
    XCTAssertEqual(audio.multichannelWrites, 3)
    audio.supportsMultichannelContent = false
    try observer.configureMultichannel(true)
    XCTAssertEqual(audio.multichannelWrites, 4)
    observer.stopObserving()
    await session.stop()
  }
  func testMatchingRouteDownmixesOnlyOnAStereoRoute() {
    func route(_ channels: Int, spatial: Bool = false) -> AudioRouteSnapshot {
      AudioRouteSnapshot(
        revision: 1, reason: 0, outputPorts: [], previousOutputPorts: nil,
        outputChannels: channels, sampleRate: 48000, spatialAudioEnabled: spatial)
    }
    XCTAssertEqual(AudioOutputMode.matchingRoute.resolved(on: nil), .direct)
    XCTAssertEqual(AudioOutputMode.matchingRoute.resolved(on: route(2)), .stereo)
    XCTAssertEqual(AudioOutputMode.matchingRoute.resolved(on: route(2, spatial: true)), .direct)
    XCTAssertEqual(AudioOutputMode.matchingRoute.resolved(on: route(6)), .direct)
    XCTAssertEqual(AudioOutputMode.surround51.resolved(on: route(2)), .surround51)
  }
  func testMatchingRouteFollowsARouteChangeOnce() async throws {
    let backend = await OutputActor.run {
      let value = FakeOutput()
      value.autoComplete = true
      return value
    }
    let worker = FakeMediaWorker()
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    try await session.play()
    let audio = FakeAudioSession()
    let observer = AudioSessionObservation(session: session, audioSession: audio, policy: .manual)
    observer.startObserving()
    try await wait { audio.routeObserverCount == 1 }
    try await session.selectAudio(.automatic, output: .matchingRoute)
    audio.sendRoute(route(1, channels: 6, port: "HDMI"))
    try await wait { worker.latestAudioSelection?.output == .direct }
    audio.sendRoute(route(2, channels: 2))
    try await wait { worker.latestAudioSelection?.output == .stereo }
    let stereoRevision = worker.latestAudioSelection?.requestRevision
    audio.sendRoute(route(3, channels: 2, port: "Speaker"))
    try await wait {
      observer.latest?.route?.outputPorts == ["Speaker"] && observer.latest?.routeAccepted == true
    }
    XCTAssertEqual(worker.latestAudioSelection?.requestRevision, stereoRevision)
    observer.stopObserving()
    await session.stop()
  }
  func testDownmixCapabilitiesFollowTheChannelCount() {
    func track(_ channels: UInt32) -> PlaybackTrack {
      var audio = KirinoAudioMetadata()
      audio.channels = channels
      return PlaybackTrack(
        id: .fixture(1), kind: .audio, codec: .aacLatm, audio: TrackAudioMetadata(audio))
    }
    XCTAssertEqual(track(24).audioDownmix, AudioDownmixCapabilities(surround51: true, stereo: true))
    XCTAssertEqual(track(6).audioDownmix, AudioDownmixCapabilities(surround51: false, stereo: true))
    XCTAssertEqual(
      track(2).audioDownmix, AudioDownmixCapabilities(surround51: false, stereo: false))
  }
  func testDeclarationDoesNotChangeCategoryModeOrActivation() async throws {
    let (session, audio, observer, _, _) = try await observer()
    try observer.configureMultichannel(true)
    try observer.configureMultichannel(false)
    XCTAssertEqual(audio.multichannelWrites, 2)
    XCTAssertEqual(audio.categoryWrites + audio.modeWrites + audio.activationWrites, 0)
    observer.stopObserving()
    await session.stop()
  }
  func testRejectedRouteSuppressesResume() async throws {
    let (session, audio, observer, _, _) = try await observer(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    observer.acceptRoute = { _ in false }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.sendRoute(route())
    try await wait { observer.latest?.routeAccepted == false }
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.suppression == .routeRejected }
    inputAssertEqual(await session.state, .paused)
    observer.stopObserving()
    await session.stop()
  }
  func testRouteWhileInterruptedDoesNotBypassManualPolicy() async throws {
    let (session, audio, observer, _, _) = try await observer()
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.sendRoute(route())
    try await wait { observer.latest?.route?.revision ?? 0 > 0 }
    audio.send(.ended(shouldResume: true))
    try await wait {
      observer.latest?.state == .resumable && observer.latest?.suppression == .manualPolicy
    }
    inputAssertEqual(await session.state, .paused)
    XCTAssertEqual(observer.latest?.suppression, .manualPolicy)
    observer.stopObserving()
    await session.stop()
  }
  func testOldSourceRouteDecisionCannotResumeNewSource() async throws {
    let (session, audio, observer, _, _) = try await observer()
    let gate = AudioRouteDecisionGate()
    observer.acceptRoute = { _ in
      await gate.wait()
      return true
    }
    audio.sendRoute(route())
    try await wait { await gate.entered }
    _ = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/replacement.ts"))))
    await gate.open()
    inputAssertEqual(await session.state, .ready)
    observer.stopObserving()
    await session.stop()
  }
  @OutputActor func testRendererSpatializationIsExplicitWithoutAudioSessionWrites() async throws {
    let normal = await MainActor.run { VideoSurface() }
    let backend = AppleRendererBackend(video: normal.renderer)
    XCTAssertEqual(backend.audio.allowedAudioSpatializationFormats, .multichannel)
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { FakeMediaWorker() })
    await session.setAudioSpatializationPolicy(.disabled)
    XCTAssertEqual(backend.audio.allowedAudioSpatializationFormats, [])
    await session.setAudioSpatializationPolicy(.multichannel)
    XCTAssertEqual(backend.audio.allowedAudioSpatializationFormats, .multichannel)
  }
  func testReplacingPendingObserverRejectsLateOldDecision() async throws {
    let (session, audio, oldObserver, output, backend) = try await observer()
    let decision = AudioRouteDecisionGate()
    oldObserver.acceptRoute = { _ in
      await decision.wait()
      return false
    }
    audio.sendRoute(route())
    try await wait { await decision.entered }
    try await wait {
      let epoch = await session.epoch
      return await output.videoEpoch == epoch
    }
    let replacement = AudioSessionObservation(
      session: session, audioSession: FakeAudioSession())
    replacement.startObserving()
    try await wait { replacement.latest?.routeAccepted == true }
    await decision.open()
    await OutputActor.run { output.setRate(1, at: .invalid) }
    inputAssertEqual(await backend.rate, 1)
    XCTAssertEqual(replacement.latest?.routeAccepted, true)
    let pcm = try AudioGainTests.pcm([Float(0.25)], flags: kAudioFormatFlagIsFloat, bits: 32)
    let epoch = await output.audioEpoch
    inputAssertEqual(await output.enqueueAudio(pcm, epoch: epoch), .accepted)
    replacement.stopObserving()
    oldObserver.stopObserving()
    await session.stop()
  }

  func testReplacingRejectedObserverClearsRouteGate() async throws {
    let (session, audio, oldObserver, output, backend) = try await observer()
    oldObserver.acceptRoute = { _ in false }
    audio.sendRoute(route())
    try await wait {
      let state = await session.state
      return oldObserver.latest?.routeAccepted == false && state == .paused
    }
    try await wait {
      let actual = await output.videoEpoch
      let expected = await session.epoch
      return actual == expected
    }
    let replacement = AudioSessionObservation(
      session: session, audioSession: FakeAudioSession())
    replacement.startObserving()
    try await wait { replacement.latest != nil }
    XCTAssertEqual(replacement.latest?.routeAccepted, true)
    await OutputActor.run { output.setRate(1, at: .invalid) }
    inputAssertEqual(await backend.rate, 1)
    let pcm = try AudioGainTests.pcm([Float(0.25)], flags: kAudioFormatFlagIsFloat, bits: 32)
    let epoch = await output.audioEpoch
    inputAssertEqual(await output.enqueueAudio(pcm, epoch: epoch), .accepted)
    inputAssertEqual(await backend.audioPTS.count, 1)
    replacement.stopObserving()
    oldObserver.stopObserving()
    await session.stop()
  }

}
private actor AudioRouteDecisionGate {
  private var continuation: CheckedContinuation<Void, Never>?
  private(set) var entered = false
  func wait() async {
    entered = true
    await withCheckedContinuation { continuation = $0 }
  }
  func open() {
    continuation?.resume()
    continuation = nil
  }
}

extension AudioSessionRouteTests {
  func testOnlyValidatedPCMIsClassifiedAsMultichannel() throws {
    let mono = try AudioGainTests.pcm([Float(0.25)], flags: kAudioFormatFlagIsFloat, bits: 32)
    let stereo = try AudioGainTests.pcm(
      [Float(0.25), 0.5], flags: kAudioFormatFlagIsFloat, bits: 32, channels: 2)
    let surround = try AudioGainTests.pcm(
      Array(repeating: Float(0.25), count: 6),
      flags: kAudioFormatFlagIsFloat, bits: 32, channels: 6,
      layoutTag: kAudioChannelLayoutTag_MPEG_5_1_A)
    XCTAssertFalse(OutputSamples.isMultichannel(mono))
    XCTAssertFalse(OutputSamples.isMultichannel(stereo))
    XCTAssertTrue(OutputSamples.isMultichannel(surround))
    XCTAssertEqual(OutputSamples.layout(surround), .surround51)
    XCTAssertFalse(OutputSamples.isMultichannel(try SyntheticSamples.video()))
  }
  func testAcceptedRouteReplaysOriginalPCMWithCurrentGainOnce() async throws {
    let (session, audio, observer, _, backend) = try await observer()
    let recorder = AudioRoutePCMRecorder()
    await OutputActor.run { backend.onAudioSample = { recorder.record($0) } }
    try await session.setVolume(2)
    let source = try AudioGainTests.pcm([Float(0.25)], flags: kAudioFormatFlagIsFloat, bits: 32)
    let media = OwnedMedia(
      sample: source, kind: .audio, trackID: .fixture(101), nativeEpoch: 1,
      formatID: 1, bytes: 4)
    let generation = await session.generation
    _ = await session.receive(.media(media, generation: generation))
    try await wait { recorder.values.count == 1 }
    XCTAssertEqual(recorder.values[0], [0.5])
    let flushes = await backend.physicalFlushCount
    try await session.setVolume(0.5)
    audio.sendRoute(route())
    try await wait { recorder.values.count == 2 }
    XCTAssertEqual(recorder.values[1], [0.125])
    XCTAssertEqual(try AudioGainTests.values(source, as: Float.self), [0.25])
    inputAssertEqual(await backend.physicalFlushCount, flushes + 1)
    await OutputActor.run { backend.onEvent?(.routeChanged) }
    try await Task.sleep(for: .milliseconds(30))
    XCTAssertEqual(recorder.values.count, 2)
    inputAssertEqual(await backend.physicalFlushCount, flushes + 1)
    inputAssertEqual(await backend.rate, 1)
    XCTAssertEqual(observer.latest?.inputLayout, .mono)
    observer.stopObserving()
    await session.stop()
  }
  func testRouteEventDuringFlushCannotReopenOldEpoch() async throws {
    let (session, audio, observer, output, backend) = try await observer()
    let source = try AudioGainTests.pcm([Float(0.25)], flags: kAudioFormatFlagIsFloat, bits: 32)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: source, kind: .audio, trackID: .fixture(101),
          nativeEpoch: 1, formatID: 1, bytes: 4), generation: await session.generation))
    await OutputActor.run {
      backend.autoComplete = false
      backend.onEvent?(.automaticFlush(at: nil))
    }
    inputAssertTrue(await backend.waitForFlush())
    let oldEpoch = await session.epoch
    let gate = AudioRouteDecisionGate()
    observer.acceptRoute = { _ in
      await gate.wait()
      return true
    }
    audio.sendRoute(route())
    try await wait { await gate.entered }
    inputAssertTrue(await session.epoch > oldEpoch)
    await OutputActor.run {
      backend.autoComplete = true
      backend.completeFlush()
    }
    try await Task.sleep(for: .milliseconds(20))
    inputAssertEqual(await backend.rate, 0)
    inputAssertEqual(await output.enqueueAudio(source, epoch: oldEpoch), .backpressure)
    await gate.open()
    try await wait { await backend.rate == 1 }
    inputAssertEqual(await output.audioEpoch, await session.epoch)
    observer.stopObserving()
    await session.stop()
  }
  func testSamePortTypeWithDifferentDeviceIdentityIsNewRoute() {
    let first = AudioRouteSnapshot(
      revision: 1, reason: 1, outputPorts: ["USBAudio"],
      previousOutputPorts: nil, outputChannels: 2, sampleRate: 48000,
      spatialAudioEnabled: false, outputUIDs: ["a"])
    let second = AudioRouteSnapshot(
      revision: 2, reason: 1, outputPorts: ["USBAudio"],
      previousOutputPorts: nil, outputChannels: 2, sampleRate: 48000,
      spatialAudioEnabled: false, outputUIDs: ["b"])
    XCTAssertFalse(first.sameOutput(as: second))
  }
}
private final class AudioRoutePCMRecorder: @unchecked Sendable {
  private let lock = NSLock()
  private var storage: [[Float]] = []
  var values: [[Float]] { lock.withLock { storage } }
  func record(_ sample: CMSampleBuffer) {
    let values = (try? AudioGainTests.values(sample, as: Float.self)) ?? []
    lock.withLock { storage.append(values) }
  }
}

extension AudioSessionRouteTests {
  func testInputFormatTransitionPreservesValidReplayAndRouteKeepsSurroundPCM() async throws {
    let (session, audio, observer, _, backend) = try await observer()
    let recorder = AudioRoutePCMRecorder()
    await OutputActor.run { backend.onAudioSample = { recorder.record($0) } }
    let generation = await session.generation
    for (index, channels) in [6, 2, 6].enumerated() {
      let sample = try AudioGainTests.pcm(
        Array(repeating: Float(index + 1) / 10, count: channels),
        flags: kAudioFormatFlagIsFloat, bits: 32, channels: UInt32(channels),
        layoutTag: channels == 6
          ? kAudioChannelLayoutTag_MPEG_5_1_A : kAudioChannelLayoutTag_Stereo)
      var timing = CMSampleTimingInfo(
        duration: CMSampleBufferGetDuration(sample),
        presentationTimeStamp: CMTime(value: Int64(7 + index), timescale: 1),
        decodeTimeStamp: .invalid)
      var retimed: CMSampleBuffer?
      XCTAssertEqual(
        CMSampleBufferCreateCopyWithNewTiming(
          allocator: nil, sampleBuffer: sample,
          sampleTimingEntryCount: 1, sampleTimingArray: &timing, sampleBufferOut: &retimed
        ), noErr)
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try XCTUnwrap(retimed), kind: .audio,
            trackID: .fixture(101), nativeEpoch: 1, formatID: UInt64(index + 1),
            bytes: channels * 4), generation: generation))
    }
    try await wait { recorder.values.count == 3 }
    try observer.configureMultichannel(true)
    audio.sendRoute(route(channels: 2))
    try await wait { recorder.values.count == 6 }
    XCTAssertEqual(recorder.values.map(\.count), [6, 2, 6, 6, 2, 6])
    XCTAssertEqual(recorder.values[3], Array(repeating: Float(0.1), count: 6))
    XCTAssertEqual(recorder.values[4], Array(repeating: Float(0.2), count: 2))
    XCTAssertEqual(recorder.values[5], Array(repeating: Float(0.3), count: 6))
    try await wait { observer.latest?.inputLayout == .surround51 }
    XCTAssertEqual(observer.latest?.route?.outputChannels, 2)
    XCTAssertEqual(observer.latest?.multichannelDeclaration, .declared(true))
    observer.stopObserving()
    await session.stop()
  }
  func testDuplicateRendererNoticeDuringRouteFlushSharesOneFlush() async throws {
    let (session, audio, observer, _, backend) = try await observer()
    let sample = try AudioGainTests.pcm([Float(0.25)], flags: kAudioFormatFlagIsFloat, bits: 32)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: sample, kind: .audio, trackID: .fixture(101),
          nativeEpoch: 1, formatID: 1, bytes: 4), generation: await session.generation))
    let baseline = await backend.physicalFlushCount
    await OutputActor.run { backend.autoComplete = false }
    audio.sendRoute(route())
    inputAssertTrue(await backend.waitForFlush())
    await OutputActor.run { backend.onEvent?(.routeChanged) }
    try await Task.sleep(for: .milliseconds(20))
    inputAssertEqual(await backend.physicalFlushCount, baseline + 1)
    await OutputActor.run {
      backend.autoComplete = true
      backend.completeFlush()
    }
    try await wait { await backend.rate == 1 }
    inputAssertEqual(await backend.physicalFlushCount, baseline + 1)
    observer.stopObserving()
    await session.stop()
  }
}

extension AudioSessionRouteTests {
  @OutputActor func testStaleRouteRecoveryCannotRewindRequestedOutputEpoch() async throws {
    let backend = FakeOutput()
    let output = AppleOutput(backend: backend)
    let newer = Task { await output.flush(at: CMTime(value: 9, timescale: 1), epoch: 9) }
    inputAssertTrue(await backend.waitForFlush())
    let older = Task { await output.flush(at: .zero, epoch: 8) }
    await Task.yield()
    backend.autoComplete = true
    backend.completeFlush()
    inputAssertTrue(await newer.value)
    inputAssertFalse(await older.value)
    inputAssertEqual(output.audioEpoch, 9)
    inputAssertEqual(backend.currentTime, CMTime(value: 9, timescale: 1))
    XCTAssertEqual(backend.physicalFlushCount, 1)
  }
}
