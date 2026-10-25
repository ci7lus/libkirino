// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class BroadcastDIITests: XCTestCase, @unchecked Sendable {
  func testUnobservedAndAcceptedEmptyAreDistinct() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let executor = BroadcastExecutor()
    let initial = try await executor.snapshot(control)
    XCTAssertEqual(initial.diis.count, 1)
    XCTAssertFalse(initial.diis[0].hasDII)
    XCTAssertEqual(initial.diis[0].state, .unobserved)
    try fixture.roster([])
    let delta = try await executor.changes(control, after: initial.cursor)
    XCTAssertEqual(delta.snapshot.diis.count, 1)
    XCTAssertTrue(delta.snapshot.diis[0].hasDII)
    XCTAssertEqual(delta.snapshot.diis[0].state, .available)
    XCTAssertTrue(delta.snapshot.diis[0].modules.isEmpty)
    XCTAssertFalse(initial.diis[0].hasDII)
  }
  func testCompletePendingRosterFlagsAndDeltaMembership() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let executor = BroadcastExecutor()
    let members: [BroadcastFixture.Module] = [
      .init(id: 7, bytes: [1, 2, 3]),
      .init(id: 8, bytes: [9], version: 4, declaredSize: 0),
    ]
    try fixture.roster(members)
    let first = try await executor.snapshot(control)
    let group = try XCTUnwrap(first.diis.first)
    XCTAssertEqual(group.modules.map(\.declaredSize), [3, 0])
    XCTAssertEqual(group.state, .available)
    XCTAssertNil(group.returnToEntryFlag)
    XCTAssertTrue(first.modules.allSatisfy { $0.state == .pending })
    try fixture.roster(members, returnToEntryFlag: false)
    let flag = try await executor.changes(control, after: first.cursor)
    XCTAssertEqual(flag.snapshot.diis.count, 1)
    XCTAssertEqual(flag.snapshot.diis[0].modules.count, 2)
    XCTAssertEqual(flag.snapshot.diis[0].returnToEntryFlag, false)
    XCTAssertNotEqual(flag.snapshot.diis[0].contentRevision, group.contentRevision)
    try fixture.roster(members, returnToEntryFlag: true)
    let entry = try await executor.changes(control, after: flag.snapshot.cursor)
    XCTAssertEqual(entry.snapshot.diis[0].returnToEntryFlag, true)
    try fixture.body([1, 2, 3])
    let body = try await executor.changes(control, after: entry.snapshot.cursor)
    XCTAssertTrue(body.snapshot.diis.isEmpty)
    XCTAssertTrue(body.deletedDIIs.isEmpty)
    XCTAssertEqual(group.modules.map(\.declaredSize), [3, 0])
  }
  func testExtractedMembersSurviveProducerAndSnapshot() async throws {
    var members: BroadcastCollection<BroadcastDIIModule>?
    do {
      let fixture = try BroadcastFixture()
      let control = fixture.control()
      let executor = BroadcastExecutor()
      try fixture.roster([.init(id: 7, bytes: [1, 2, 3])], returnToEntryFlag: true)
      let snapshot = try await executor.snapshot(control)
      members = snapshot.diis[0].modules
      control.disable()
    }
    XCTAssertEqual(members?.first?.declaredSize, 3)
    XCTAssertEqual(members?.first?.key.componentTag, 0x40)
    members = nil
  }
  func testRemovedDIIIsNotAnAcceptedEmptyReplacement() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let executor = BroadcastExecutor()
    try fixture.roster([])
    let first = try await executor.snapshot(control)
    XCTAssertTrue(first.diis[0].hasDII)
    try fixture.removeCarousel()
    let removed = try await executor.changes(control, after: first.cursor)
    XCTAssertTrue(removed.snapshot.diis.isEmpty)
    XCTAssertEqual(Array(removed.deletedDIIs), [first.diis[0].identity])
  }
  func testDIIMetadataHonorsCopiedByteBudget() async throws {
    var limits = KirinoBroadcastLimits()
    limits.max_copied_bytes = 512
    let fixture = try BroadcastFixture(limits: limits)
    try fixture.roster([])
    let executor = BroadcastExecutor()
    do {
      _ = try await executor.snapshot(fixture.control())
      XCTFail("DII conversion exceeded its shared copy budget")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .limited) }
    var work = KirinoBroadcastWork()
    try broadcastStatus(kirino_broadcast_work(fixture.collector, &work))
    XCTAssertEqual(work.retention.copied_bytes, 0)
  }
}
