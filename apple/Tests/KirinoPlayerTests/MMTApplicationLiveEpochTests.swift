// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class MMTApplicationLiveEpochTests: XCTestCase, @unchecked Sendable {
  func testInitialHTMLRemainsAvailableWhenReceptionOutrunsDisplayedClockHistory() async throws {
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
    var receiver = MMTTestReader(observation.reception)
    let values = MMTLiveEpochValues()
    let consumer = Task {
      do {
        for try await delivery in observation { await values.accept(delivery) }
        await values.end()
      } catch { await values.failed(error) }
    }
    defer { consumer.cancel() }
    try await session.play()
    server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1) + f.resources(version: 1, sequence: 2, mpu: 1)
        + f.ntp(group: 4))
    let baseline = try await receiver.baseline()
    if baseline.directories.isEmpty {
      _ = try await receiver.directory(named: MMTApplicationLiveFixture.baseDirectory)
    }
    server.sendLive(
      f.media(groups: 5..<6) + f.ntp(group: 5)
        + f.media(groups: 6..<7) + f.ntp(group: 6))
    try await wait { await values.latestDirectory != nil }
    advancing.cancel()
    displaying.cancel()
    await advancing.value
    await displaying.value
    let epoch = await session.epoch
    let firstAITValue = await values.latestAIT
    let firstDirectoryValue = await values.latestDirectory
    let firstAIT = try XCTUnwrap(firstAITValue)
    let firstDirectory = try XCTUnwrap(firstDirectoryValue)
    let reuseCount = await OutputActor.run { backend.displayedReuse.count }
    var ahead = Data()
    for group in 7..<107 { ahead += f.ntp(group: group) }
    // The following raw AIT proves that the real receiver consumed all 100
    // NTP packets. It is beyond the displayed point and must stay future.
    ahead += f.application(version: 2, sequence: 2, control: 4)
    server.sendLive(ahead)
    let received = try await receiver.change(.ait)
    XCTAssertEqual(received.ait?.receipt.wireVersion, 2)
    try await wait { await OutputActor.run { backend.displayedReuse.count >= reuseCount + 10 } }
    inputAssertEqual(await session.epoch, epoch)
    inputAssertTrue(await observation.isCurrent(firstAIT))
    let html = try await observation.resource(
      path: MMTApplicationLiveFixture.initialPath,
      in: firstDirectory.scope, timeout: .seconds(5))
    XCTAssertEqual(String(data: html.body, encoding: .utf8), MMTApplicationLiveFixture.html)
    inputAssertTrue(await observation.isCurrent(html.receipt))
    inputAssertEqual(await values.latestAIT?.incarnation, firstAIT.incarnation)
    inputAssertFalse(await values.ended)
  }
  func testDelayedInitialHTMLCompletesAcrossNativeEpochChange() async throws {
    try await startupAcrossEpoch(cached: false)
  }
  func testRetainedHTMLRequiresNewPresentationReceipt() async throws {
    try await startupAcrossEpoch(cached: true)
  }
  func testServiceChangeRetiresRevalidatedApplication() async throws {
    try await startupAcrossEpoch(cached: true, switchService: true)
  }
  private func startupAcrossEpoch(cached: Bool, switchService: Bool = false) async throws {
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
    let catalog = try await session.prepare(input)
    let capture = try await input.attach(.captureFeed)
    defer { Task { await input.detach(capture) } }
    let observation = try await session.observeMMTApplicationPresentation(
      limits: .init(maxHistory: 512))
    let bound = Task {
      try? await Task.sleep(for: .seconds(20))
      if !Task.isCancelled { await observation.cancel() }
    }
    defer { bound.cancel() }
    var receiver = MMTTestReader(observation.reception)
    let values = MMTLiveEpochValues()
    let consumer = Task {
      do {
        for try await delivery in observation { await values.accept(delivery) }
        await values.end()
      } catch { await values.failed(error) }
    }
    defer { consumer.cancel() }
    try await session.play()
    server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1, dataUnitCount: cached ? 3 : 1)
        + f.ntp(group: 4))
    let baseline = try await receiver.baseline()
    if baseline.directories.isEmpty {
      _ = try await receiver.directory(named: MMTApplicationLiveFixture.baseDirectory)
    }
    // Resource metadata is published by a separate worker. Present a later
    // media point only after its actual completion offset is known.
    server.sendLive(
      f.media(groups: 5..<6) + f.ntp(group: 5)
        + f.media(groups: 6..<7) + f.ntp(group: 6))
    try await wait { await values.latestDirectory != nil }
    let before = await session.epoch
    let firstAITValue = await values.latestAIT
    let firstAIT = try XCTUnwrap(firstAITValue)
    let firstValue = await values.latestDirectory
    let first = try XCTUnwrap(firstValue)
    inputAssertTrue(await observation.isCurrent(firstAIT))
    let retained = observation.reception
    var original: MMTApplicationResource?
    var originalCache: MMTApplicationDirectoryCache?
    if cached {
      let value = try await observation.resource(
        path: MMTApplicationLiveFixture.initialPath, in: first.scope)
      original = value
      originalCache = try await observation.storeDirectory(prefix: "ui/", in: first.scope)
      XCTAssertEqual(String(data: value.body, encoding: .utf8), MMTApplicationLiveFixture.html)
    }
    let pending = Task {
      try await observation.resource(
        path: MMTApplicationLiveFixture.initialPath, in: first.scope, timeout: .seconds(8))
    }
    defer { pending.cancel() }
    let pendingCache = Task {
      try await observation.storeDirectory(prefix: "ui/", in: first.scope, timeout: .seconds(8))
    }
    defer { pendingCache.cancel() }
    // MPU/packet identities continue, but the declared source DTS rolls back
    // one MPU. The real parser and worker must adopt a new native epoch.
    server.sendLive(f.media(groups: 7..<9, timingOffset: -57_600) + f.ntp(group: 7))
    try await wait { await session.epoch > before }
    let after = await session.epoch
    inputAssertFalse(await observation.isCurrent(firstAIT))
    if let original { inputAssertFalse(await observation.isCurrent(original.receipt)) }
    if let originalCache { inputAssertFalse(await observation.isCurrent(originalCache.receipt)) }
    XCTAssertTrue(
      observation.reception === retained, "A clock change must retain broadcast reception")
    guard !retained.hasEnded else {
      return XCTFail("A clock change must not end broadcast reception")
    }
    inputAssertFalse(await values.ended)
    try await wait {
      guard let current = await values.latestDirectory else { return false }
      return current.scope.presentationEpoch == after
    }
    let currentValue = await values.latestDirectory
    let current = try XCTUnwrap(currentValue)
    let currentAITValue = await values.latestAIT
    let currentAIT = try XCTUnwrap(currentAITValue)
    XCTAssertNotEqual(current.scope.presentationEpoch, first.scope.presentationEpoch)
    XCTAssertEqual(
      currentAIT.incarnation, firstAIT.incarnation, "Revalidate retained AIT without retransmission"
    )
    inputAssertTrue(await observation.isCurrent(currentAIT))
    if !cached {
      do {
        _ = try await pending.value
        XCTFail("Old resource scope must expire")
      } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .stale) }
      do {
        _ = try await pendingCache.value
        XCTFail("Old directory scope must expire")
      } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .stale) }
      server.sendLive(f.resources(version: 1, sequence: 3, mpu: 1))
    }
    let html = try await observation.resource(
      path: MMTApplicationLiveFixture.initialPath,
      in: current.scope, timeout: .seconds(5))
    XCTAssertEqual(String(data: html.body, encoding: .utf8), MMTApplicationLiveFixture.html)
    inputAssertTrue(await observation.isCurrent(html.receipt))
    let directoryCache = try await observation.storeDirectory(prefix: "ui/", in: current.scope)
    inputAssertTrue(await observation.isCurrent(directoryCache.receipt))
    XCTAssertEqual(
      String(
        data: try directoryCache.resource(path: MMTApplicationLiveFixture.initialPath).body,
        encoding: .utf8), MMTApplicationLiveFixture.html)
    originalCache?.release()
    // Ordinary following MPUs retain the epoch and the completed application.
    server.sendLive(f.media(groups: 9..<11, timingOffset: -57_600) + f.ntp(group: 9))
    try await wait { await OutputActor.run { backend.currentTime.seconds > 4.8 } }
    inputAssertEqual(await session.epoch, after)
    inputAssertTrue(await observation.isCurrent(html.receipt))
    let error = await values.error
    XCTAssertNil(error)
    if switchService {
      let information = await session.serviceInformation()
      let alternate = try XCTUnwrap(
        information.services.compactMap(\.id).first { $0 != catalog.serviceID })
      let replacement = Task { try await session.prepare(input, service: .canonical(alternate)) }
      defer { replacement.cancel() }
      try await wait {
        guard let reader = await input.statistics().playbackReader else { return false }
        return reader.lastReadAt == nil
      }
      server.sendLive(
        f.packageList(sequence: 2) + f.media(groups: 11..<14, timingOffset: -57_600)
          + f.ntp(group: 12))
      let selected = try await replacement.value
      XCTAssertEqual(selected.serviceID, alternate)
      try await session.play()
      try await wait { await values.ended }
      inputAssertFalse(await observation.isCurrent(currentAIT))
      inputAssertFalse(await observation.isCurrent(html.receipt))
      inputAssertFalse(await observation.isCurrent(directoryCache.receipt))
      let fresh = try await session.observeMMTApplicationPresentation()
      var iterator = fresh.makeAsyncIterator()
      guard case .baseline(let state) = try await iterator.next() else {
        return XCTFail("Expected a new baseline")
      }
      XCTAssertNil(state.ait, "The previous service's application must not survive selection")
      await fresh.cancel()
    }
    server.disconnect()
    try await wait { await values.ended }
    inputAssertFalse(await observation.isCurrent(currentAIT))
    inputAssertFalse(await observation.isCurrent(html.receipt))
    inputAssertFalse(await observation.isCurrent(directoryCache.receipt))
    directoryCache.release()
  }
  private func wait(_ condition: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(10)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      try await Task.sleep(for: .milliseconds(10))
    }
    throw MMTApplicationDataError.timedOut
  }
}

private actor MMTLiveEpochValues {
  var latestAIT: MMTApplicationReceipt?
  var latestDirectory: MMTApplicationDirectory?
  var ended = false
  var error: String?
  func end() { ended = true }
  func failed(_ error: Error) {
    self.error = String(describing: error)
    ended = true
  }
  func accept(_ delivery: MMTApplicationPresentationDelivery) {
    let states: [MMTApplicationPresentationState]
    switch delivery {
    case .baseline(let state): states = [state]
    case .changes(let changes): states = changes.map(\.state)
    default: return
    }
    for state in states {
      latestAIT = state.ait?.receipt
      latestDirectory = state.directories.first
    }
  }
}
