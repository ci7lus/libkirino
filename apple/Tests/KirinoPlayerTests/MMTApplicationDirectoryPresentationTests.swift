// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class MMTApplicationDirectoryPresentationTests: XCTestCase, @unchecked Sendable {
  func testLiveDirectoryWaitsForLastFileAtQualifiedPresentationAndEOF() async throws {
    try await liveDirectory(complete: true)
  }
  func testIncompleteDirectoryFailsAtPresentationEOF() async throws {
    try await liveDirectory(complete: false)
  }
  func testScopeReplacementBetweenCacheCaptureAndCompletionIsStale() async throws {
    try await liveDirectory(complete: true, replacingBeforeCompletion: true)
  }
  private func liveDirectory(complete: Bool, replacingBeforeCompletion: Bool = false) async throws {
    let f = MMTApplicationLiveFixture(entry: .broadcast)
    let server = try HTTPFixtureServer(
      .persistent, body: f.recording(groups: 1..<4, applications: false))
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let advancing = await backend.advancingClock()
    let displaying = await backend.displayingAtClock()
    defer {
      advancing.cancel()
      displaying.cancel()
      server.stop()
      Task { await session.stop() }
    }
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 2 << 20))
    _ = try await session.prepare(input)
    let capture = try await input.attach(.captureFeed)
    defer { Task { await input.detach(capture) } }
    let observation = try await session.observeMMTApplicationPresentation(
      limits: .init(maxHistory: 512))
    let bound = Task {
      try? await Task.sleep(for: .seconds(20))
      if !Task.isCancelled { await observation.cancel() }
    }
    defer { bound.cancel() }
    let values = MMTDirectoryPresentationValues()
    let consumer = Task {
      do { for try await delivery in observation { await values.accept(delivery) } } catch {
        await values.fail(error)
      }
    }
    defer { consumer.cancel() }
    try await session.play()
    server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1, dataUnitCount: 2)
        + f.ntp(group: 4) + f.media(groups: 5..<7) + f.ntp(group: 6))
    try await wait { await values.directory != nil }
    advancing.cancel()
    displaying.cancel()
    await advancing.value
    await displaying.value
    let directoryValue = await values.directory
    let directory = try XCTUnwrap(directoryValue)
    let contents = try await observation.directoryContents(prefix: "ui/", in: directory.scope)
    XCTAssertEqual(contents.status, .pending)
    XCTAssertEqual(contents.receivedCount, 1)
    do {
      _ = try await observation.storeDirectory(
        prefix: "ui/", in: directory.scope, timeout: .milliseconds(40))
      XCTFail("Incomplete directory")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .timedOut) }
    if !complete {
      await observation.coordinator.endPresentation()
      do {
        _ = try await observation.storeDirectory(
          prefix: "ui/", in: directory.scope, timeout: .milliseconds(100))
        XCTFail("EOF cannot complete a partial directory")
      } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .unavailableAtEnd) }
      return
    }
    try await wait { await values.revisions[directory.scope] != nil }
    let initialRevision = await values.revisions[directory.scope] ?? 0
    let waiting = Task { try await observation.storeDirectory(prefix: "ui/", in: directory.scope) }
    defer { waiting.cancel() }
    server.sendLive(f.resources(version: 1, sequence: 3, mpu: 1))
    let cache = try await waiting.value
    inputAssertTrue(await observation.isCurrent(cache.receipt))
    try await wait { await (values.revisions[directory.scope] ?? 0) > initialRevision }
    let withdrawals = await values.withdrawals
    XCTAssertFalse(
      withdrawals.contains(directory.scope), "A late file cannot withdraw its continuing scope")
    XCTAssertEqual(cache.contents.files.map(\.path), ["ui/index.html", "ui/theme.css"])
    XCTAssertEqual(
      String(data: try cache.resource(path: "ui/index.html").body, encoding: .utf8),
      MMTApplicationLiveFixture.html)
    if replacingBeforeCompletion {
      let executor = MMTDirectoryManualExecutor()
      let completion = MMTDirectoryCompletion()
      let storing = Task(executorPreference: executor) {
        do {
          completion.set(
            .success(
              try await observation.storeDirectory(
                prefix: "ui/", in: directory.scope, timeout: .seconds(20))))
        } catch { completion.set(.failure(error)) }
      }
      defer { storing.cancel() }
      // Run the caller to its actor hop, then capture the native bundle.
      // Hold the caller's continuation until a new catalogue is presented.
      for _ in 0..<2 {
        try await wait { executor.hasPending }
        executor.runNext()
      }
      try await wait { executor.hasPending }
      XCTAssertNil(completion.result)
      let nextAdvancing = await backend.advancingClock()
      let nextDisplaying = await backend.displayingAtClock()
      defer {
        nextAdvancing.cancel()
        nextDisplaying.cancel()
      }
      server.sendLive(
        f.media(groups: 7..<8) + f.directory(version: 2, sequence: 4)
          + f.resources(version: 2, sequence: 5, mpu: 2) + f.ntp(group: 7)
          + f.media(groups: 8..<10) + f.ntp(group: 9))
      try await wait { await values.directory.map { $0.scope != directory.scope } == true }
      nextAdvancing.cancel()
      nextDisplaying.cancel()
      await nextAdvancing.value
      await nextDisplaying.value
      let nextValue = await values.directory
      let next = try XCTUnwrap(nextValue)
      XCTAssertEqual(next.scope.presentationEpoch, directory.scope.presentationEpoch)
      inputAssertFalse(await observation.isCurrent(cache.receipt))
      while completion.result == nil {
        try await wait { executor.hasPending }
        executor.runNext()
      }
      await storing.value
      switch try XCTUnwrap(completion.result) {
      case .success(let obsolete):
        obsolete.release()
        XCTFail("A scope replaced between capture and completion must fail stale")
      case .failure(let error): XCTAssertEqual(error as? MMTApplicationDataError, .stale)
      }
      return
    }
    await observation.coordinator.endPresentation()
    inputAssertTrue(observation.lifetime.atEnd)
    inputAssertTrue(await observation.isCurrent(cache.receipt))
    let eofCache = try await observation.storeDirectory(prefix: "ui/", in: directory.scope)
    eofCache.release()
    await observation.cancel()
    inputAssertFalse(await observation.isCurrent(cache.receipt))
    do {
      _ = try await observation.storeDirectory(prefix: "ui/", in: directory.scope)
      XCTFail("Ended lifetime")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .cancelled) }
    let failure = await values.error
    XCTAssertNil(failure)
  }

  private func wait(_ condition: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(10)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      try await Task.sleep(for: .milliseconds(10))
    }
    XCTFail("Timed out waiting for a qualified directory")
    throw MMTApplicationDataError.timedOut
  }
}

private actor MMTDirectoryPresentationValues {
  var directory: MMTApplicationDirectory?
  var error: String?
  var revisions: [MMTApplicationResourceScope: UInt64] = [:]
  var withdrawals: Set<MMTApplicationResourceScope> = []
  func fail(_ error: Error) { self.error = String(describing: error) }
  func accept(_ delivery: MMTApplicationPresentationDelivery) {
    switch delivery {
    case .baseline(let state): directory = state.directories.first
    case .changes(let changes): for change in changes { directory = change.state.directories.first }
    case .resourcesChanged(let changes):
      for change in changes {
        switch change {
        case .updated(let scope, let revision): revisions[scope] = revision
        case .withdrawn(let scope): withdrawals.insert(scope)
        }
      }
    default: break
    }
  }
}

// Control only this request's jobs, leaving the real receiver and presentation
// coordinator free to advance between capture and caller resumption.
private final class MMTDirectoryManualExecutor: TaskExecutor, @unchecked Sendable {
  private let lock = NSLock()
  private var jobs: [UnownedJob] = []
  var hasPending: Bool { lock.withLock { !jobs.isEmpty } }
  func enqueue(_ job: consuming ExecutorJob) {
    let unowned = UnownedJob(job)
    lock.withLock { jobs.append(unowned) }
  }
  func runNext() {
    let job = lock.withLock { jobs.removeFirst() }
    job.runSynchronously(on: asUnownedTaskExecutor())
  }
}
private final class MMTDirectoryCompletion: @unchecked Sendable {
  private let lock = NSLock()
  private var value: Result<MMTApplicationDirectoryCache, Error>?
  var result: Result<MMTApplicationDirectoryCache, Error>? { lock.withLock { value } }
  func set(_ value: Result<MMTApplicationDirectoryCache, Error>) {
    lock.withLock { self.value = value }
  }
}
