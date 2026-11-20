import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTApplicationRecordingTests: XCTestCase, @unchecked Sendable {
  private func state(_ version: UInt64, epoch: UInt64) -> MMTApplicationPresentationState {
    var v = KirinoMMTApplicationStateView()
    let o = KirinoObservationID(source: .init(value: 1), acquisition_epoch: epoch)
    v.service = .init(source: o.source, value: 1)
    v.has_ait = true
    v.has_route = true
    v.route.flow_generation = 1
    v.route.event_route_count = 1
    v.route.event_routes.0 = .init(tag: 40, packet: 0xff10)
    v.receipt = .init(
      collector_id: 1, request_revision: epoch, observation: o, service: v.service,
      ait_incarnation: version, wire_version: UInt8(version), completion_offset: 1)
    return .init(native: v, observation: o, presentationEpoch: epoch, recording: true)
  }
  private func event(_ id: UInt64, target: Int64, epoch: UInt64 = 1)
    -> MMTApplicationPresentationEventCandidate
  {
    var v = KirinoMMTApplicationEventView()
    v.receipt.incarnation = id
    v.receipt.tag = 40
    v.receipt.observation = .init(source: .init(value: 1), acquisition_epoch: epoch)
    v.receipt.service = .init(source: .init(value: 1), value: 1)
    v.receipt.route_generation = 1
    v.receipt.source_packet = 0xff10
    return .init(
      payload: .init(v), activationMicroseconds: target, targetMicroseconds: target,
      unsupported: nil)
  }
  func testRecordingPauseRateAndEOFDrain() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40]))
    let a = state(1, epoch: 1)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 1, utcLowerMicroseconds: 10, latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 10, kind: .ait, state: a)]))
    _ = try await lease.mailbox.next()
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 11,
        paused: true, events: [event(2, target: 11), event(3, target: 14)]))
    // A half-speed clock advances one unit; a double-speed update crosses the remaining target.
    await coordinator.accept(.init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 12))
    guard case .event(let first) = try await lease.mailbox.next() else {
      return XCTFail("Expected resumed event")
    }
    XCTAssertEqual(first.signal.incarnation, 2)
    await coordinator.accept(.init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 14))
    await coordinator.endPresentation()
    guard case .event(let last) = try await lease.mailbox.next() else {
      return XCTFail("EOF must drain deliveries")
    }
    XCTAssertEqual(last.signal.incarnation, 3)
    let end = try await lease.mailbox.next()
    XCTAssertNil(end)
  }
  func testSeekWithdrawsReceiptsAndSuppressesPreroll() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    let a = state(1, epoch: 1)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 1, utcLowerMicroseconds: 10,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 10, kind: .ait, state: a)]))
    _ = try await lease.mailbox.next()
    await coordinator.resetPresentation(epoch: 2)
    inputAssertFalse(await coordinator.isCurrent(try XCTUnwrap(a.ait?.receipt)))
    guard case .gap(.presentationChanged) = try await lease.mailbox.next() else {
      return XCTFail("Expected epoch gap")
    }
    guard case .baseline(let pending) = try await lease.mailbox.next() else {
      return XCTFail("Expected pending")
    }
    XCTAssertEqual(pending.status, .pending)
    XCTAssertNil(pending.ait)
    try await coordinator.setEventSelection(.init(generalTags: [40]))
    let b = state(1, epoch: 2)
    await coordinator.accept(
      .init(
        epoch: 2, receiverSequence: 4, utcLowerMicroseconds: 20,
        latestState: b,
        states: [.init(sequence: 1, activationMicroseconds: 18, kind: .ait, state: b)],
        events: [
          event(2, target: 19, epoch: 2), event(3, target: 20, epoch: 2),
          event(4, target: 22, epoch: 2),
        ]))
    _ = try await lease.mailbox.next()
    guard case .event(let current) = try await lease.mailbox.next() else {
      return XCTFail("Expected landing event")
    }
    XCTAssertEqual(current.signal.incarnation, 3)  // Preroll event 2 must not replay.
    await coordinator.close()
  }
  func testRecordingUnsupportedDescriptorsDoNotFallback() {
    var view = KirinoMMTApplicationView()
    view.recording_support = KIRINO_MMT_APPLICATION_RECORDING_UNSUPPORTED
    let url = Array("https://example.invalid/app".utf8)
    url.withUnsafeBufferPointer { bytes in
      view.entry.kind = KIRINO_MMT_APPLICATION_ENTRY_HTTP
      view.entry.value.http_url = .init(data: bytes.baseAddress, size: bytes.count)
      XCTAssertNotNil(MMTApplication(view).entry)
      let app = MMTApplication(view, recording: true)
      XCTAssertNil(app.entry)
      XCTAssertEqual(app.recordingSupport, .unsupported)
    }
  }
  func testLocalAndHTTPRecordingSeekWaitsForRetransmission() async throws {
    let fixture = MMTApplicationLiveFixture(entry: .broadcast)
    let body = fixture.recording(groups: 1..<24)
    let file = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".mmts")
    try body.write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    for mode in [HTTPFixtureServer.Mode?.none, .range] {
      let server = try mode.map { try HTTPFixtureServer($0, body: body) }
      let source: PlaybackSourceContext
      if let server {
        source = try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording)))
      } else {
        source = try PlaybackSourceContext(.file(file))
      }
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let session = await PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
      let values = MMTRecordingValues()
      var consumer: Task<Void, Never>?
      let advancing = await backend.advancingClock()
      let displaying = await backend.displayingAtClock()
      do {
        _ = try await session.prepare(source)
        let observation = try await session.observeMMTApplicationPresentation(
          limits: .init(maxHistory: 1024))
        consumer = Task {
          do {
            for try await delivery in observation { await values.accept(delivery) }
            await values.end()
          } catch { await values.failed(error) }
        }
        try await session.play()
        try await wait { await values.latestAIT != nil }
        let oldValue = await values.latestAIT
        let old = try XCTUnwrap(oldValue)
        let directoryValue = await values.latestDirectory
        let directory = try XCTUnwrap(directoryValue)
        let resource = try await observation.resource(
          path: MMTApplicationLiveFixture.initialPath, in: directory.scope)
        XCTAssertEqual(String(data: resource.body, encoding: .utf8), MMTApplicationLiveFixture.html)
        let cache = try await observation.storeDirectory(prefix: "ui/", in: directory.scope)
        await session.pause()
        inputAssertTrue(await observation.isCurrent(cache.receipt))
        inputAssertTrue(await observation.isCurrent(old))
        let before = server?.requests.count
        _ = try await session.seek(toByteFraction: 0.45)
        inputAssertFalse(await observation.isCurrent(old))
        inputAssertFalse(await observation.isCurrent(resource.receipt))
        inputAssertFalse(await observation.isCurrent(cache.receipt))
        cache.release()
        try await session.play()
        try await wait {
          guard let value = await values.latestAIT, value.presentationEpoch != old.presentationEpoch
          else { return false }
          return await observation.isCurrent(value)
        }
        await session.pause()
        try await wait {
          guard let value = await values.latestAIT else { return false }
          return await observation.isCurrent(value)
        }
        let freshValue = await values.latestAIT
        let fresh = try XCTUnwrap(freshValue)
        inputAssertTrue(await observation.isCurrent(fresh))
        let gaps = await values.gaps
        XCTAssertGreaterThan(gaps, 0)
        if let before, let server { XCTAssertLessThanOrEqual(server.requests.count, before + 1) }
        await observation.cancel()
      } catch {
        await session.stop()
        advancing.cancel()
        displaying.cancel()
        consumer?.cancel()
        server?.stop()
        throw error
      }
      await session.stop()
      advancing.cancel()
      displaying.cancel()
      consumer?.cancel()
      server?.stop()
    }
  }

  func testNoRetransmissionStaysPendingWithoutHistoryRead() async throws {
    let body = MMTApplicationLiveFixture(entry: .broadcast).recording(
      groups: 1..<16, applications: false)
    let server = try HTTPFixtureServer(.ignored, body: body)
    defer { server.stop() }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let advancing = await backend.advancingClock()
    let displaying = await backend.displayingAtClock()
    defer {
      advancing.cancel()
      displaying.cancel()
      Task { await session.stop() }
    }
    _ = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let before = server.requests.count
    let observation = try await session.observeMMTApplicationPresentation()
    let values = MMTRecordingValues()
    let consumer = Task {
      do {
        for try await delivery in observation { await values.accept(delivery) }
        await values.end()
      } catch { await values.failed(error) }
    }
    defer { consumer.cancel() }
    try await session.play()
    try await wait {
      await OutputActor.run { backend.videoPTS.count > 5 && backend.currentTime.seconds > 0.2 }
    }
    let ait = await values.latestAIT
    XCTAssertNil(ait)
    XCTAssertEqual(server.requests.count, before)
    try await session.setRate(2)
    try await wait { await values.ended }
    inputAssertTrue(await observation.lifetime.atEnd)
    let stillMissing = await values.latestAIT
    XCTAssertNil(stillMissing)
    XCTAssertEqual(server.requests.count, before)
    await observation.cancel()
  }

  func testPublicPresentationDeliversVisibilityLCTAndEMT() async throws {
    let body = MMTApplicationLiveFixture(entry: .broadcast, presentationSignals: true).recording(
      groups: 1..<20)
    let file = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".mmts")
    try body.write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let advancing = await backend.advancingClock()
    let displaying = await backend.displayingAtClock()
    defer {
      advancing.cancel()
      displaying.cancel()
      Task { await session.stop() }
    }
    _ = try await session.prepare(PlaybackSourceContext(.file(file)))
    let observation = try await session.observeMMTApplicationPresentation(
      limits: .init(maxHistory: 512))
    try await observation.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
    let values = MMTRecordingValues()
    let consumer = Task {
      do { for try await delivery in observation { await values.accept(delivery) } } catch {
        await values.failed(error)
      }
    }
    defer { consumer.cancel() }
    try await session.setRate(2)
    try await session.play()
    try await wait { await values.hasSignals }
    let events = await values.events
    XCTAssertTrue(events.allSatisfy { $0.signal.tag == 40 && $0.privateData == Data([0xa5]) })
    XCTAssertEqual(Set(events.map { $0.signal.incarnation }).count, events.count)
    XCTAssertTrue(events.contains { $0.timeMode == 0 })
    XCTAssertTrue(events.contains { $0.timeMode == 2 })
    await observation.cancel()
  }

  func testEOFResourceAvailabilityRemainsDistinct() async throws {
    let fixture = MMTApplicationLiveFixture(entry: .broadcast)
    for available in [false, true] {
      var body = fixture.packageList(sequence: 1) + fixture.ntp(group: 0)
      for group in 1..<12 {
        body += fixture.media(groups: group..<(group + 1))
        body += fixture.application(version: 1, sequence: group)
        body += fixture.directory(version: 1, sequence: 3 * group)
        body += fixture.resources(
          version: 1, sequence: 3 * group + 1, mpu: 1, includeDataUnits: available)
        body += fixture.ntp(group: group)
      }
      let file = FileManager.default.temporaryDirectory.appendingPathComponent(
        UUID().uuidString + ".mmts")
      try body.write(to: file)
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let session = await PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
      let advancing = await backend.advancingClock()
      let displaying = await backend.displayingAtClock()
      let values = MMTRecordingValues()
      var consumer: Task<Void, Never>?
      do {
        _ = try await session.prepare(PlaybackSourceContext(.file(file)))
        let observation = try await session.observeMMTApplicationPresentation(
          limits: .init(maxHistory: 256))
        consumer = Task {
          do {
            for try await delivery in observation { await values.accept(delivery) }
            await values.end()
          } catch { await values.failed(error) }
        }
        try await session.setRate(2)
        try await session.play()
        try await wait { await values.latestDirectory != nil }
        let directoryValue = await values.latestDirectory
        let directory = try XCTUnwrap(directoryValue)
        let result = Task {
          try await observation.resource(
            path: MMTApplicationLiveFixture.initialPath,
            in: directory.scope, timeout: .seconds(15))
        }
        let directoryResult = Task {
          try await observation.storeDirectory(
            prefix: "ui/", in: directory.scope, timeout: .seconds(15))
        }
        defer {
          result.cancel()
          directoryResult.cancel()
        }
        try await wait { await values.ended }
        if available {
          let resource = try await result.value
          XCTAssertEqual(
            String(data: resource.body, encoding: .utf8), MMTApplicationLiveFixture.html)
          inputAssertTrue(await observation.isCurrent(resource.receipt))
          let afterEOF = try await observation.resource(
            path: MMTApplicationLiveFixture.initialPath, in: directory.scope)
          XCTAssertEqual(afterEOF.body, resource.body)
          let cache = try await directoryResult.value
          inputAssertTrue(await observation.isCurrent(cache.receipt))
          XCTAssertEqual(cache.contents.receivedCount, 2)
          XCTAssertEqual(
            try cache.resource(path: MMTApplicationLiveFixture.initialPath).body, resource.body)
          cache.release()
        } else {
          do {
            _ = try await result.value
            XCTFail("Missing bytes must not become success at EOF")
          } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .unavailableAtEnd) }
          do {
            _ = try await directoryResult.value
            XCTFail("Missing directory bodies at EOF")
          } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .unavailableAtEnd) }
        }
        await observation.cancel()
      } catch {
        await session.stop()
        advancing.cancel()
        displaying.cancel()
        consumer?.cancel()
        try? FileManager.default.removeItem(at: file)
        throw error
      }
      await session.stop()
      advancing.cancel()
      displaying.cancel()
      consumer?.cancel()
      try FileManager.default.removeItem(at: file)
    }
  }
  private func wait(_ condition: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(8)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      try await Task.sleep(for: .milliseconds(20))
    }
    XCTFail("Timed out waiting for presentation")
    throw MMTApplicationDataError.timedOut
  }

}

private actor MMTRecordingValues {
  var latestAIT: MMTApplicationReceipt?
  var latestDirectory: MMTApplicationDirectory?
  var hasSignals: Bool { events.count >= 2 && hasBlackLayout && hasVisibleApplication }
  var events: [MMTApplicationEvent] = []
  var hasBlackLayout = false, hasVisibleApplication = false
  var gaps = 0
  var ended = false
  func end() { ended = true }
  var error: String?
  func failed(_ error: Error) { self.error = String(describing: error) }
  func accept(_ delivery: MMTApplicationPresentationDelivery) {
    let states: [MMTApplicationPresentationState]
    switch delivery {
    case .baseline(let value): states = [value]
    case .changes(let values): states = values.map(\.state)
    case .gap:
      gaps += 1
      states = []
    case .event(let value):
      events.append(value)
      states = []
    default: states = []
    }
    for state in states {
      if state.layout?.backgroundColorRGB == 0 { hasBlackLayout = true }
      if case .declared(let fields) = state.ait?.applications.first?.descriptor,
        fields.visibility == .usersAndApplications
      {
        hasVisibleApplication = true
      }
      if let ait = state.ait { latestAIT = ait.receipt }
      if let directory = state.directories.first { latestDirectory = directory }
    }
  }
}
