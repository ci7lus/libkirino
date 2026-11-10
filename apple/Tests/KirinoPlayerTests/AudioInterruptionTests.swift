// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest

@testable import KirinoPlayer

@MainActor final class AudioInterruptionTests: XCTestCase {
  private var configuredOutput: AppleOutput?
  private func wait(_ predicate: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(2)
    while !(await predicate()), ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(await predicate())
  }
  private func setup(policy: AudioInterruptionPolicy = .manual) async throws
    -> (PlaybackSession, FakeAudioSession, AudioSessionObservation)
  {
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    configuredOutput = output
    let session = PlaybackSession(output: output, workerFactory: { FakeMediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    try await session.play()
    let audio = FakeAudioSession()
    let observer = AudioSessionObservation(
      session: session, audioSession: audio, policy: policy)
    observer.startObserving()
    try await wait { audio.observerCount == 1 }
    return (session, audio, observer)
  }
  func testDefaultPolicyDoesNotResumeAfterShouldResume() async throws {
    let (session, audio, observer) = try await setup()
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: true))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.state == .resumable }
    inputAssertEqual(await session.state, .paused)
    XCTAssertEqual(observer.latest?.suppression, .manualPolicy)
    XCTAssertEqual(observer.latest?.wasSuspended, true)
    XCTAssertEqual(audio.categoryWrites + audio.modeWrites + audio.activationWrites, 0)
    observer.stopObserving()
    await session.stop()
  }
  func testOptInResumesOnlyUnchangedPlayingIntent() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    var activations = 0
    observer.prepareForResume = {
      activations += 1
      return true
    }
    let revision = await session.userOperationRevision
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    inputAssertEqual(await session.userOperationRevision, revision)
    audio.send(.ended(shouldResume: true))
    try await wait { await session.state == .playing }
    inputAssertEqual(await session.userOperationRevision, revision)
    try await wait { observer.latest?.state == .inactive }
    XCTAssertEqual(observer.latest?.canResume, false)
    XCTAssertEqual(activations, 1)
    observer.stopObserving()
    await session.stop()
  }
  func testRecordingPauseDuringInterruptionSuppressesResumeWithoutGenerationChange() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    let generation = await session.generation
    await session.pause()
    inputAssertEqual(await session.generation, generation)
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.state == .resumable }
    inputAssertEqual(await session.state, .paused)
    XCTAssertEqual(observer.latest?.suppression, .userOperationChanged)
    observer.stopObserving()
    await session.stop()
  }
  func testStopSourceReplacementAndLateEndSuppressResume() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    await session.stop()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/replacement.ts"))))
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.state == .resumable }
    inputAssertEqual(await session.state, .ready)
    XCTAssertEqual(observer.latest?.suppression, .sourceChanged)
    observer.stopObserving()
    await session.stop()
  }
  func testNestedBeginAndDuplicateEndAreIdempotent() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    var activations = 0
    observer.prepareForResume = {
      activations += 1
      return true
    }
    audio.send(.began(wasSuspended: false))
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: true))
    audio.send(.ended(shouldResume: true))
    try await wait { await session.state == .playing }
    XCTAssertEqual(activations, 1)
    observer.stopObserving()
    await session.stop()
  }
  func testAdapterTeardownRejectsLateNotification() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    let late = audio.savedInterruption
    observer.stopObserving()
    XCTAssertEqual(audio.observerCount, 0)
    late?(.ended(shouldResume: true))
    try await wait { await session.audioInterruptionState == .inactive }
    inputAssertEqual(await session.state, .paused)
    await session.stop()
  }
  func testVolumeMuteDuringInterruptionAreRetained() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    let revision = await session.userOperationRevision
    try await session.setVolume(1.5)
    await session.setMuted(true)
    audio.send(.ended(shouldResume: true))
    try await wait { await session.state == .playing }
    inputAssertEqual(await session.userOperationRevision, revision)
    observer.stopObserving()
    await session.stop()
    let output = try XCTUnwrap(configuredOutput)
    inputAssertEqual(await output.gain, 1.5)
    inputAssertTrue(await OutputActor.run { (output.backend as! FakeOutput).muted })
  }
}

extension AudioInterruptionTests {
  func testEndWhileLivePauseStillJoiningResumesAtMostOnce() async throws {
    let join = AudioInterruptionGate()
    let first = FakeMediaWorker(finite: false, seekable: false, onJoin: { await join.wait() })
    let workers = AudioInterruptionWorkers([
      first, FakeMediaWorker(finite: false, seekable: false),
    ])
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    try await session.play()
    let audio = FakeAudioSession()
    let observer = AudioSessionObservation(
      session: session, audioSession: audio, policy: .resumeIfUnchanged)
    var activations = 0
    observer.prepareForResume = {
      activations += 1
      return true
    }
    observer.startObserving()
    try await wait { audio.observerCount == 1 }
    let revision = await session.userOperationRevision
    audio.send(.began(wasSuspended: false))
    try await wait { await join.entered }
    audio.send(.ended(shouldResume: true))
    audio.send(.ended(shouldResume: true))
    await Task.yield()
    XCTAssertEqual(activations, 0)
    await join.open()
    try await wait { await session.state == .playing }
    XCTAssertEqual(activations, 1)
    inputAssertEqual(await session.userOperationRevision, revision)
    inputAssertEqual(await session.activeWorkers, 1)
    observer.stopObserving()
    await session.stop()
  }
  func testLateActivationCannotOverrideUserPause() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    let activation = AudioInterruptionGate()
    observer.prepareForResume = {
      await activation.wait()
      return true
    }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: true))
    try await wait { await activation.entered }
    await session.pause()
    await activation.open()
    try await wait { observer.latest?.suppression == .userOperationChanged }
    inputAssertEqual(await session.state, .paused)
    observer.stopObserving()
    await session.stop()
  }
  func testPlayWhileInterruptedDoesNotOpenOSGate() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    try await session.play()
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.audioInterruptionState, .suspended)
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.suppression == .userOperationChanged }
    inputAssertEqual(await session.state, .paused)
    try await session.play()
    inputAssertEqual(await session.state, .playing)
    observer.stopObserving()
    await session.stop()
  }
  func testInvalidatedRegistrationCannotReplaceCurrentObserver() async throws {
    let (session, audio, observer) = try await setup()
    let old = AudioSessionObservationScope(observer: UUID())
    old.invalidate()
    await session.registerAudioSession(
      AudioSessionRegistration(
        scope: old, policy: .resumeIfUnchanged,
        prepareForResume: { true }, emit: { _ in }, routeSnapshot: { nil },
        acceptRoute: { _ in true }, declaration: AudioDeclarationState()))
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    observer.stopObserving()
    await session.stop()
  }
  func testOptInWithoutActivationCallbackAndInitiallyPausedNeverResume() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.suppression == .activationFailed }
    inputAssertEqual(await session.state, .paused)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.suppression == .noPlayingIntent }
    inputAssertEqual(await session.state, .paused)
    observer.stopObserving()
    await session.stop()
  }
}
private actor AudioInterruptionGate {
  private var continuations: [CheckedContinuation<Void, Never>] = []
  private var isOpen = false
  private(set) var entered = false
  func wait() async {
    entered = true
    guard !isOpen else { return }
    await withCheckedContinuation { continuations.append($0) }
  }
  func open() {
    isOpen = true
    let waiting = continuations
    continuations.removeAll()
    for continuation in waiting { continuation.resume() }
  }
}
private final class AudioInterruptionWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private var workers: [FakeMediaWorker]
  init(_ workers: [FakeMediaWorker]) { self.workers = workers }
  func next() -> FakeMediaWorker { lock.withLock { workers.removeFirst() } }
}

extension AudioInterruptionTests {
  func testLiveAutomaticResumeReopensWithFreshHeaders() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let headers = AudioInterruptionHeaders()
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let original = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: server.url, kind: .live,
            headers: { ["X-Attempt": String(await headers.next())] }))))
    try await session.play()
    let revision = await session.userOperationRevision
    let audio = FakeAudioSession()
    let observer = AudioSessionObservation(
      session: session, audioSession: audio, policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    observer.startObserving()
    try await wait { audio.observerCount == 1 }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    inputAssertEqual(await session.activeWorkers, 0)
    try await wait { server.activeConnections == 0 }
    audio.send(.ended(shouldResume: true))
    try await wait { await session.state == .playing }
    inputAssertEqual(await session.userOperationRevision, revision)
    let currentSource = await session.inputCapabilities?.sourceID
    XCTAssertNotEqual(currentSource, original.sourceID)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[0].contains("X-Attempt: 1"))
    if server.requests.count > 1 { XCTAssertTrue(server.requests[1].contains("X-Attempt: 2")) }
    observer.stopObserving()
    await session.stop()
  }
}
private actor AudioInterruptionHeaders {
  private var count = 0
  func next() -> Int {
    count += 1
    return count
  }
}

extension AudioInterruptionTests {
  func testEndedPlaybackAndSystemDeniedNeverResume() async throws {
    let (session, audio, observer) = try await setup(policy: .resumeIfUnchanged)
    observer.prepareForResume = { true }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: false))
    try await wait { observer.latest?.suppression == .systemDenied }
    inputAssertEqual(await session.state, .paused)
    try await session.play()
    let generation = await session.generation
    _ = await session.receive(.ended(generation: generation))
    try await wait { await session.state == .ended }
    audio.send(.began(wasSuspended: false))
    try await wait { await session.audioInterruptionState == .suspended }
    audio.send(.ended(shouldResume: true))
    try await wait { observer.latest?.suppression == .noPlayingIntent }
    inputAssertEqual(await session.state, .ended)
    observer.stopObserving()
    await session.stop()
  }
}
