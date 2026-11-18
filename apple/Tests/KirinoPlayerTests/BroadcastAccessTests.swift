// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class BroadcastAccessTests: XCTestCase, @unchecked Sendable {
  @OutputActor func testBroadcastRequestReachesWorkerAfterEOF() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let url = root.appendingPathComponent(".local/fixtures/p3-audio-only.ts")
    let backend = FakeOutput()
    backend.autoComplete = true
    let clock = backend.advancingClock()
    defer { clock.cancel() }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setBroadcastRequest(.init(information: [.catalog]))
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    try await session.play()
    let endDeadline = ContinuousClock.now + .seconds(10)
    while await session.state != .ended, ContinuousClock.now < endDeadline {
      try await Task.sleep(for: .milliseconds(10))
    }
    let ended = await session.state
    XCTAssertEqual(ended, .ended)
    _ = try await session.broadcastSnapshot()
    await session.setBroadcastRequest(.init(information: [.catalog, .resources]))
    let requestDeadline = ContinuousClock.now + .seconds(1)
    var applied = false
    while !applied, ContinuousClock.now < requestDeadline {
      do {
        _ = try await session.broadcastSnapshot()
        applied = true
      } catch BroadcastAccessError.pending {
        try await Task.sleep(for: .milliseconds(10))
      }
    }
    await session.stop()
    XCTAssertTrue(applied)
  }

  private final class UpdateCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var value = 0
    var count: Int { lock.withLock { value } }
    func increment() { lock.withLock { value += 1 } }
  }
  private func waitForCount(_ counter: UpdateCounter, above value: Int) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while counter.count <= value, ContinuousClock.now < deadline {
      try? await Task.sleep(for: .milliseconds(5))
    }
  }

  func testUpdatesFollowPublishedChangesOnly() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let updates = try control.updates()
    let counter = UpdateCounter()
    let consumer = Task {
      for await _ in updates { counter.increment() }
    }
    defer { consumer.cancel() }
    try fixture.configure(.init(information: [.catalog]), control: control)
    try await Task.sleep(for: .milliseconds(200))
    let configured = counter.count
    try fixture.headers()
    try fixture.flush()
    await waitForCount(counter, above: configured)
    XCTAssertGreaterThan(counter.count, configured, "a new catalog publication was not announced")
    try await Task.sleep(for: .milliseconds(100))
    let published = counter.count
    try await Task.sleep(for: .milliseconds(300))
    XCTAssertEqual(counter.count, published, "an unchanged collector announced an update")
    control.disable()
  }

  func testOmittedIndependentBroadcastViewsReportLimited() async throws {
    let fixture = try BroadcastFixture()
    try fixture.load([1, 2, 3])
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      "kirino-broadcast-omitted-\(UUID().uuidString).ts")
    try fixture.inputData.write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(.file(url)),
      request: AnalysisRequest(
        information: [.applications, .resources], maxSnapshots: 1,
        modules: [.init(serviceID: 100, componentTag: 0x40, moduleID: 7)]))
    XCTAssertTrue(result.omitted.contains(.applications))
    XCTAssertTrue(result.omitted.contains(.resources))
    let snapshot = try await result.broadcastSnapshot()
    XCTAssertEqual(snapshot.catalogState, .limited)
    XCTAssertEqual(snapshot.resourceState, .limited)
    XCTAssertTrue(snapshot.modules.isEmpty)
  }
  func testModuleWaitDeadlineCancellationAndRecovery() async throws {
    let fixture = try BroadcastFixture()
    try fixture.roster([.init(id: 7, bytes: [1, 2, 3])])
    let key = BroadcastModuleKey(try fixture.key())
    let control = fixture.control()
    let executor = BroadcastExecutor()
    do {
      _ = try await executor.module(control, key: key, timeout: .milliseconds(1))
      XCTFail("pending module acquired")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .deadline) }
    for _ in 0..<9 {
      let pending = Task {
        try await executor.module(control, key: key, timeout: .seconds(2))
      }
      try await Task.sleep(for: .milliseconds(2))
      pending.cancel()
      do {
        _ = try await pending.value
        XCTFail("cancelled module acquired")
      } catch { XCTAssertEqual(error as? BroadcastAccessError, .cancelled) }
    }
    try fixture.body([1, 2, 3])
    let value = try await executor.module(control, key: key, timeout: .seconds(1))
    XCTAssertEqual(try value.resources[0].copyBody(), Data([1, 2, 3]))
  }
  @OutputActor func testNativePlayerCollectsBeforeProjectionAndRetainsBodyAfterStop() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: text/plain\r\n\r\none".utf8))
    let bytes = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/p3-audio-only.ts"))
    let input = try fixture.addingResources(to: bytes)
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      "kirino-player-broadcast-\(UUID().uuidString).ts")
    try input.write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setBroadcastRequest(BroadcastRequest(information: [.resources]))
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    let deadline = ContinuousClock.now + .seconds(2)
    var key: BroadcastModuleKey?
    while key == nil && ContinuousClock.now < deadline {
      do {
        key = try await session.broadcastSnapshot().modules.first(where: {
          $0.state == .available
        })?.key
      } catch BroadcastAccessError.pending {} catch BroadcastAccessError.stale {}
      if key == nil { try await Task.sleep(for: .milliseconds(10)) }
    }
    let current = try XCTUnwrap(key)
    let module = try await session.module(current, timeout: .seconds(1))
    let resource = try XCTUnwrap(module.resources.first)
    await session.stop()
    XCTAssertEqual(try resource.copyBody(), Data("one".utf8))
    do {
      _ = try await session.broadcastSnapshot()
      XCTFail("stopped getter collected")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .disabled) }
  }
  func testOldEpochCannotPopulateCurrentCache() async throws {
    let fixture = try BroadcastFixture()
    try fixture.load([1, 2, 3])
    let oldKey = BroadcastModuleKey(try fixture.key())
    let oldOwner = try fixture.bundle()
    let control = fixture.control()
    let executor = BroadcastExecutor()
    _ = try await executor.snapshot(control)
    try fixture.beginEpoch()
    try fixture.load([4, 5, 6])
    let current = try await executor.snapshot(control)
    let key = try XCTUnwrap(current.modules.first?.key)
    XCTAssertEqual(key.observation.source, oldKey.observation.source)
    XCTAssertNotEqual(key.observation.acquisitionEpoch, oldKey.observation.acquisitionEpoch)
    var cache = BroadcastMetadataCache()
    cache.activate(BroadcastCacheScope(key))
    XCTAssertThrowsError(try cache.metadata(oldOwner)) {
      XCTAssertEqual($0 as? BroadcastAccessError, .stale)
    }
    do {
      _ = try await executor.module(control, key: oldKey, timeout: .seconds(1))
      XCTFail("old epoch acquired")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .stale) }
    XCTAssertEqual(
      try BroadcastMetadataStorage(owner: oldOwner).snapshot(owner: oldOwner).resources[0]
        .copyBody(), Data([1, 2, 3]))
  }
  func testScopeExpansionStartsPendingAndUnrequestDisablesGetters() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let executor = BroadcastExecutor()
    try fixture.configure(BroadcastRequest(componentTags: [0x41]), control: control)
    try fixture.headers()
    try fixture.configure(BroadcastRequest(), control: control)
    let pending = try await executor.snapshot(control)
    XCTAssertTrue(pending.modules.isEmpty)
    XCTAssertEqual(pending.resourceState, .unobserved)
    try fixture.headers()
    try fixture.load([1, 2, 3])
    let available = try await executor.snapshot(control)
    XCTAssertEqual(available.modules.count, 1)
    try fixture.configure(.disabled, control: control)
    do {
      _ = try await executor.snapshot(control)
      XCTFail("unrequested getter succeeded")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .disabled) }
  }
  func testUnchangedAndSingleModuleConversion() async throws {
    func multipart(_ label: String) -> [UInt8] {
      var value = "Content-Type: multipart/mixed; boundary=p\r\n\r\n"
      for index in 0..<16 {
        value +=
          "--p\r\nContent-Type: text/plain\r\nContent-Location: \(label)/\(index)\r\n\r\nx\r\n"
      }
      return Array((value + "--p--\r\n").utf8)
    }
    let fixture = try BroadcastFixture()
    let one = multipart("one")
    let two = multipart("two")
    try fixture.roster([.init(id: 7, bytes: one), .init(id: 8, bytes: two)])
    try fixture.body(one)
    try fixture.body(two, module: 8)
    let control = fixture.control()
    let executor = BroadcastExecutor()
    let initial = try await executor.snapshot(control)
    XCTAssertEqual(initial.modules.count, 2)
    let before = executor.work.value
    for _ in 0..<100 { _ = try await executor.snapshot(control) }
    XCTAssertEqual(
      executor.work.value.swiftMetadataConversions, before.swiftMetadataConversions)
    try fixture.roster([.init(id: 7, bytes: one, version: 2), .init(id: 8, bytes: two)])
    try fixture.body(one, version: 2)
    let delta = try await executor.changes(control, after: initial.cursor)
    XCTAssertFalse(delta.snapshot.modules.contains { $0.key.moduleID == 8 })
    XCTAssertEqual(
      executor.work.value.swiftMetadataConversions - before.swiftMetadataConversions, 16)
    XCTAssertEqual(executor.work.value.bodyCopyBytes, 0)
  }
  func testModuleIdentityIgnoresCurrentTransaction() throws {
    let fixture = try BroadcastFixture()
    try fixture.load([1, 2, 3])
    var native = try fixture.key()
    let original = BroadcastModuleKey(native)
    native.transaction_id &+= 4
    let updated = BroadcastModuleKey(native)
    XCTAssertNotEqual(updated.transactionID, original.transactionID)
    XCTAssertEqual(updated, original)
    XCTAssertEqual(Set([original, updated]).count, 1)
  }
  func testDeletedModulesDoNotRepopulateCache() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let executor = BroadcastExecutor()
    let initial = try await executor.snapshot(control)
    try fixture.load([1, 2, 3])
    let old = BroadcastModuleKey(try fixture.key())
    try fixture.load([4, 5, 6], version: 2)
    let current = BroadcastModuleKey(try fixture.key())
    let delta = try await executor.changes(control, after: initial.cursor)
    XCTAssertTrue(delta.deletedModules.contains(old))
    XCTAssertEqual(delta.snapshot.modules.count, 1)
    XCTAssertEqual(delta.snapshot.modules[0].key, current)
    XCTAssertEqual(delta.snapshot.modules[0].resourceCount, 1)
  }
  func testIndependentRunnerReturnsOwnedCatalogAndResources() async throws {
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: text/plain\r\n\r\none".utf8))
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      "kirino-broadcast-\(UUID().uuidString).ts")
    try fixture.inputData.write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(.file(url)),
      request: AnalysisRequest(
        information: [.applications, .resources],
        modules: [BroadcastModuleSelector(serviceID: 100, componentTag: 0x40, moduleID: 7)])
    )
    XCTAssertEqual(result.termination, .satisfied)
    XCTAssertEqual(result.trackCount, 0)
    let snapshot = try await result.broadcastSnapshot()
    XCTAssertEqual(snapshot.catalog?.services.first?.serviceID, 100)
    XCTAssertEqual(snapshot.modules.count, 1)
    XCTAssertEqual(snapshot.diis.count, 1)
    XCTAssertTrue(snapshot.diis[0].hasDII)
    XCTAssertEqual(snapshot.diis[0].state, .available)
    XCTAssertEqual(
      snapshot.diis[0].modules[0].declaredSize,
      UInt32("Content-Type: text/plain\r\n\r\none".utf8.count))
    let key = try XCTUnwrap(snapshot.modules.first?.key)
    let module = try await result.module(key)
    let resource = try XCTUnwrap(module.resources.first)
    XCTAssertEqual(try resource.copyBody(), Data("one".utf8))
  }
  @OutputActor func testSessionGettersStayDisabledWithoutARequestAndAfterStop() async throws {
    let output = FakeOutput()
    output.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: output), workerFactory: { FakeMediaWorker() })
    do {
      _ = try await session.broadcastSnapshot()
      XCTFail("disabled getter succeeded")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .disabled) }
    await session.setBroadcastRequest(BroadcastRequest())
    await session.stop()
    do {
      _ = try await session.broadcastSnapshot()
      XCTFail("stopped getter succeeded")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .disabled) }
  }
  func testCollectionWithoutProjection() async throws {
    let fixture = try BroadcastFixture()
    let executor = BroadcastExecutor()
    try fixture.load(Array("Content-Type: text/plain\r\n\r\none".utf8))
    let work = executor.work.value
    XCTAssertEqual(work.swiftMetadataConversions, 0)
    XCTAssertEqual(work.bodyCopyBytes, 0)
    let control = fixture.control()
    let snapshot = try await executor.snapshot(control)
    XCTAssertEqual(snapshot.catalog?.services.first?.components.first?.componentTag, 0x40)
    XCTAssertEqual(snapshot.modules.count, 1)
    XCTAssertEqual(snapshot.modules[0].resourceCount, 1)
    XCTAssertEqual(
      snapshot.modules[0].resources[0].mime, .available(type: "text", subtype: "plain"))
    for _ in 0..<100 { _ = try await executor.snapshot(control) }
    let after = executor.work.value
    XCTAssertEqual(after.swiftMetadataConversions, 1)
    XCTAssertEqual(after.bodyCopyBytes, 0)
  }
  func testUnchangedModuleReusesMetadataAndIndex() throws {
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: text/plain\r\n\r\none".utf8))
    let work = BroadcastWorkCounter()
    let owner = try fixture.bundle(work: work)
    var cache = BroadcastMetadataCache()
    cache.activate(BroadcastCacheScope(BroadcastModuleKey(try fixture.key())))
    let first = try cache.metadata(owner)
    let before = work.value
    for _ in 0..<100 {
      let freshOwner = try fixture.bundle(work: work)
      XCTAssertTrue(try cache.metadata(freshOwner) === first)
    }
    XCTAssertEqual(work.value.swiftMetadataConversions, before.swiftMetadataConversions)
    XCTAssertEqual(work.value.metadataCopyBytes, before.metadataCopyBytes)
    XCTAssertEqual(work.value.bodyCopyBytes, 0)
    XCTAssertEqual(cache.count, 1)
    cache.remove([first.key])
    XCTAssertEqual(cache.count, 0)
    XCTAssertFalse(try cache.metadata(owner) === first)
  }
  func testOldScopeCannotPopulateCurrentCache() throws {
    let old = try BroadcastFixture()
    let current = try BroadcastFixture()
    try old.load([1, 2, 3])
    try current.load([1, 2, 3])
    let owner = try old.bundle()
    var cache = BroadcastMetadataCache()
    cache.activate(BroadcastCacheScope(BroadcastModuleKey(try current.key())))
    XCTAssertThrowsError(try cache.metadata(owner)) {
      XCTAssertEqual($0 as? BroadcastAccessError, .stale)
    }
    XCTAssertEqual(cache.count, 0)
  }
  func testMetadataCacheRetainsAtMost32Modules() throws {
    let fixture = try BroadcastFixture()
    try fixture.load([1, 2, 3])
    var cache = BroadcastMetadataCache()
    cache.activate(BroadcastCacheScope(BroadcastModuleKey(try fixture.key())))
    var oldest: BroadcastMetadataStorage?
    for id in 7..<47 {
      try fixture.load([1, 2, 3], module: UInt16(id))
      let value = try cache.metadata(fixture.bundle(module: UInt16(id)))
      if oldest == nil { oldest = value }
      XCTAssertLessThanOrEqual(cache.count, 32)
    }
    XCTAssertEqual(cache.count, 32)
    XCTAssertEqual(oldest?.values.first?.byteCount, 3)
  }
  func testOwnedModulePreservesHeadersAndBodyAfterProducer() throws {
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: text/plain\r\n\r\none".utf8))
    let work = BroadcastWorkCounter()
    let owner = try fixture.bundle(work: work)
    let metadata = try BroadcastMetadataStorage(owner: owner)
    let snapshot = try metadata.snapshot(owner: owner)
    XCTAssertEqual(snapshot.resources.count, 1)
    XCTAssertNil(snapshot.resources[0].metadata.contentLocation)
    XCTAssertEqual(
      snapshot.resources[0].metadata.mime, .available(type: "text", subtype: "plain"))
    XCTAssertEqual(work.value.bodyCopyBytes, 0)
    fixture.closeInput()
    XCTAssertEqual(try snapshot.resources[0].copyBody(), Data("one".utf8))
    XCTAssertEqual(work.value.bodyCopyBytes, 3)
  }
  func testScopedIndexQuarantinesDuplicateIdentity() throws {
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: text/plain\r\nContent-Location:\r\n\r\none".utf8))
    let owner = try fixture.bundle()
    let metadata = try BroadcastMetadataStorage(owner: owner)
    let descriptor = metadata.values[0]
    XCTAssertEqual(descriptor.contentLocation?.utf8, "")
    XCTAssertEqual(descriptor.mime, .available(type: "text", subtype: "plain"))
    var index = BroadcastResourceIndex()
    index.insert(0, for: descriptor)
    XCTAssertEqual(index.ordinal(for: descriptor), 0)
    let other = try BroadcastFixture()
    try other.load(Array("Content-Type: text/plain\r\nContent-Location:\r\n\r\none".utf8))
    let foreign = try BroadcastMetadataStorage(owner: other.bundle()).values[0]
    XCTAssertNil(index.ordinal(for: foreign))
    index.insert(0, for: descriptor)
    XCTAssertNil(index.ordinal(for: descriptor))
    XCTAssertEqual(
      try metadata.snapshot(owner: owner).resources[0].copyBody(), Data("one".utf8))
  }
  func testMalformedMIMEIsRejectedByNativeParser() throws {
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: invalid\r\n\r\none".utf8))
    XCTAssertThrowsError(try fixture.bundle()) {
      XCTAssertEqual($0 as? BroadcastAccessError, .unsupported)
    }
  }
  func testCompleteMembershipBeyond256Resources() throws {
    var payload = "Content-Type: multipart/mixed; boundary=p\r\n\r\n"
    for _ in 0..<257 {
      payload += "--p\r\nContent-Type: text/plain\r\nContent-Location: ../same\r\n\r\nx\r\n"
    }
    payload += "--p--\r\n"
    let fixture = try BroadcastFixture()
    try fixture.load(Array(payload.utf8))
    let work = BroadcastWorkCounter()
    let owner = try fixture.bundle(work: work)
    let metadata = try BroadcastMetadataStorage(owner: owner)
    let snapshot = try metadata.snapshot(owner: owner)
    XCTAssertEqual(snapshot.resources.count, 257)
    XCTAssertEqual(snapshot.resources.last?.metadata.locator?.utf8, "../same")
    XCTAssertEqual(try snapshot.resources[256].copyBody(), Data([120]))
    XCTAssertEqual(work.value.swiftMetadataConversions, 257)
    XCTAssertEqual(work.value.bodyCopyBytes, 1)
  }
  func testRetainedSmallAndLargeCopiesConsumeSharedBudget() throws {
    for count in [3, 512 * 1024] {
      var limits = KirinoBroadcastLimits()
      limits.max_copied_bytes = count == 3 ? 8192 : 1_200_000
      let fixture = try BroadcastFixture(limits: limits)
      try fixture.load(Array(repeating: 0x5a, count: count))
      let work = BroadcastWorkCounter()
      let owner = try fixture.bundle(work: work)
      let module = try BroadcastMetadataStorage(owner: owner).snapshot(owner: owner)
      let resource = module.resources[0]
      var held: [Data] = []
      var limited = false
      for _ in 0..<256 {
        do { held.append(try resource.copyBody()) } catch BroadcastAccessError.limited {
          limited = true
          break
        }
      }
      XCTAssertTrue(limited)
      XCTAssertGreaterThanOrEqual(held.count, 2)
      XCTAssertEqual(held[0].count, count)
      XCTAssertEqual(held[0].first, 0x5a)
      let copied = work.value.bodyCopyBytes
      held.removeLast()
      let recovered = try resource.copyBody()
      XCTAssertEqual(recovered.count, count)
      XCTAssertEqual(work.value.bodyCopyBytes, copied + UInt64(count))
      fixture.closeInput()
      XCTAssertEqual(held[0].first, 0x5a)
    }
  }
}
