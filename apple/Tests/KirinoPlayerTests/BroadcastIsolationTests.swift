// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class BroadcastIsolationTests: XCTestCase, @unchecked Sendable {
  private func multipart(_ label: String) -> [UInt8] {
    var value = "Content-Type: multipart/mixed; boundary=p\r\n\r\n"
    for i in 0..<16 {
      value +=
        "--p\r\nContent-Type: text/plain\r\nContent-Location: \(label)/\(i)\r\n\r\nx\r\n"
    }
    return Array((value + "--p--\r\n").utf8)
  }
  func testUnchangedPollsAndSingleModuleDoOnlyRequestedWork() async throws {
    let fixture = try BroadcastFixture()
    let first = multipart("first")
    let second = multipart("second")
    try fixture.roster([.init(id: 7, bytes: first), .init(id: 8, bytes: second)])
    try fixture.body(first)
    try fixture.body(second, module: 8)
    let executor = BroadcastExecutor()
    let control = fixture.control()
    let initial = try await executor.snapshot(control)
    let before = executor.work.value
    XCTAssertEqual(before.swiftMetadataConversions, 32)
    XCTAssertGreaterThan(before.cacheKeyHashTargets, 0)
    for _ in 0..<10000 { _ = try await executor.snapshot(control) }
    let after = executor.work.value
    XCTAssertEqual(after.swiftMetadataConversions, before.swiftMetadataConversions)
    XCTAssertEqual(after.metadataCopyBytes, before.metadataCopyBytes)
    XCTAssertEqual(after.bodyCopyBytes, 0)
    XCTAssertEqual(after.cacheKeyHashTargets, before.cacheKeyHashTargets)
    XCTAssertEqual(after.cacheKeyEqualityTargets, before.cacheKeyEqualityTargets)
    try fixture.roster([.init(id: 7, bytes: first, version: 2), .init(id: 8, bytes: second)])
    try fixture.body(first, version: 2)
    let delta = try await executor.changes(control, after: initial.cursor)
    XCTAssertTrue(delta.snapshot.modules.allSatisfy { $0.key.moduleID == 7 })
    XCTAssertEqual(
      executor.work.value.swiftMetadataConversions - after.swiftMetadataConversions, 16)
    XCTAssertEqual(executor.work.value.bodyCopyBytes, 0)
    let stats = try await executor.statistics(control)
    XCTAssertGreaterThan(stats.native["ingressCopyBytes"] ?? 0, 0)
    XCTAssertGreaterThan(stats.native["moduleMetadataCopies"] ?? 0, 0)
    XCTAssertGreaterThan(stats.queueWait["samples"] ?? 0, 10000)
  }
  @OutputActor func testSlowConsumerCannotHoldAudioOrCancel() async throws {
    let fixture = try BroadcastFixture()
    let body = multipart("file")
    let roster = (7..<135).map { BroadcastFixture.Module(id: UInt16($0), bytes: body) }
    try fixture.roster(roster)
    for module in roster { try fixture.body(body, module: module.id) }
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let original = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/audio-delivery.ts"))
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      "kirino-broadcast-isolation-\(UUID().uuidString).ts")
    try fixture.addingResources(to: original).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.videoResult = .backpressure
    backend.audioResult = .backpressure
    var audioFrames = 0
    backend.onAudioSample = { audioFrames += CMSampleBufferGetNumSamples($0) }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setBroadcastRequest(.init(information: [.catalog, .resources]))
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    try await session.play()
    var snapshot: BroadcastSnapshot?
    let ready = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < ready {
      if let current = try? await session.broadcastSnapshot(),
        current.modules.filter({ $0.state == .available }).count == 128
      {
        snapshot = current
        break
      }
      try await Task.sleep(for: .milliseconds(5))
    }
    let catalog = try XCTUnwrap(snapshot)
    XCTAssertEqual(catalog.modules.reduce(0) { $0 + $1.resources.count }, 2048)
    let key = try XCTUnwrap(catalog.modules.first?.key)
    let slow = Task.detached {
      var retained: [BroadcastModuleSnapshot] = []
      while !Task.isCancelled {
        do {
          retained.append(try await session.module(key, timeout: .seconds(30)))
        } catch BroadcastAccessError.limited {
          try? await Task.sleep(for: .milliseconds(5))
        } catch { break }
        await Task.yield()
      }
      return retained.count
    }
    let quotaDeadline = ContinuousClock.now + .seconds(1)
    var pressured = try await session.broadcastStatistics()
    while (pressured.retained["handles"] ?? 0) < 127 && ContinuousClock.now < quotaDeadline {
      try await Task.sleep(for: .milliseconds(5))
      pressured = try await session.broadcastStatistics()
    }
    XCTAssertGreaterThanOrEqual(pressured.retained["handles"] ?? 0, 127)
    let before = audioFrames
    backend.audioResult = .accepted
    _ = await session.pump()
    let audioDeadline = ContinuousClock.now + .seconds(3)
    while audioFrames < 97280 && ContinuousClock.now < audioDeadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    XCTAssertGreaterThan(audioFrames, before)
    XCTAssertEqual(audioFrames, 97280)
    XCTAssertTrue(backend.videoPTS.isEmpty)
    await session.pause()
    let stop = ContinuousClock.now
    slow.cancel()
    await session.stop()
    let retained = await slow.value
    XCTAssertGreaterThan(retained, 0)
    XCTAssertLessThan(stop.duration(to: .now), .milliseconds(500))
    inputAssertEqual(await session.activeWorkers, 0)
    inputAssertEqual(await session.acceptedStaleEvents, 0)
    let stats = try await session.broadcastStatistics()
    XCTAssertFalse(stats.active)
    XCTAssertEqual(stats.retained["waiters"], 0)
    XCTAssertEqual(stats.retained["reservations"], 0)
  }
}
