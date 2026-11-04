// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTEvidenceTests: XCTestCase, @unchecked Sendable {
  func testUsedAndSupportingClockReceiptsCopyIndependently() {
    var native = KirinoMMTClockSourceView()
    native.has_used_receipts = true
    var used = KirinoMMTMappingReceiptsView()
    var supporting = KirinoMMTMappingReceiptsView()
    used.timestamp.range = .init(begin: 10, end: 20)
    used.timestamp.source_packet_id = 7
    used.timestamp.table_version = 3
    used.extended_timestamp.range = .init(begin: 30, end: 40)
    supporting.timestamp.range = .init(begin: 50, end: 60)
    supporting.extended_timestamp.range = .init(begin: 70, end: 80)
    let copied = withUnsafePointer(to: &used) { u in
      withUnsafePointer(to: &supporting) { s in
        native.used_receipts = u
        native.supporting_receipts = s
        return MMTClockSource(native, nil)
      }
    }
    native.used_receipts = nil
    native.supporting_receipts = nil
    used.timestamp.range.begin = 999
    XCTAssertEqual(copied.usedReceipts?.timestamp.range.begin, 10)
    XCTAssertEqual(copied.usedReceipts?.timestamp.sourcePacketID, 7)
    XCTAssertEqual(copied.usedReceipts?.timestamp.tableVersion, 3)
    XCTAssertEqual(copied.usedReceipts?.extendedTimestamp.range.begin, 30)
    XCTAssertEqual(copied.supportingReceipts?.timestamp.range.begin, 50)
    XCTAssertEqual(copied.supportingReceipts?.extendedTimestamp.range.begin, 70)
    native.has_used_receipts = false
    XCTAssertNil(MMTClockSource(native, nil).usedReceipts)
  }
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/mmt-information.mmts")
  }
  private func publication() throws -> NativeInformationPublication {
    var config = KirinoAnalysisConfig()
    config.transport = KIRINO_TRANSPORT_MMT
    var raw: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &raw), KIRINO_OK)
    let analysis = try XCTUnwrap(raw)
    defer { kirino_analysis_destroy(analysis) }
    let data = try Data(contentsOf: fixture)
    data.withUnsafeBytes {
      XCTAssertEqual(
        kirino_analysis_feed(analysis, $0.bindMemory(to: UInt8.self).baseAddress, $0.count, 0),
        KIRINO_OK)
    }
    XCTAssertEqual(kirino_analysis_finish(analysis), KIRINO_OK)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &snapshot), KIRINO_OK)
    let si = try XCTUnwrap(snapshot)
    let summary = try XCTUnwrap(kirino_si_snapshot_view(si)?.pointee.acquisition)
    var format = KirinoInputInfo()
    format.source = summary.observation.source
    format.outer = KIRINO_OUTER_TLV
    format.inner = KIRINO_INNER_MMT
    format.state = KIRINO_INPUT_IDENTIFIED
    return .init(
      generation: 1, summary: summary, format: InputFormatInformation(format),
      time: RecordingTimeInformation(.init()), si: NativeSIInformation(adopting: si), clock: nil)
  }
  func testEscapedDataAndNestedArraysKeepTheirCopyReservation() async throws {
    let native = try publication()
    let si = try XCTUnwrap(native.si?.handle)
    for kind in 0..<3 {
      let before = kirino_si_available_copied_bytes(si)
      var value: MMTEvidenceSnapshot? = MMTEvidenceProjector.copy(si, summary: native.summary)
      var data: Data?
      var timestamps: [MMTMPUTimestamp]?
      var offsets: [MMTClockOffset]?
      if kind == 0 { data = value?.flowBindings.first?.flow.sourceAddress }
      if kind == 1 { timestamps = value?.mptObservations.first?.assets[0].timestamps }
      if kind == 2 {
        offsets = value?.mptObservations.first?.assets[0].extendedTimestamps[0].ptsOffsets
      }
      value = nil
      XCTAssertLessThan(kirino_si_available_copied_bytes(si), before)
      if kind == 0 { XCTAssertEqual(data?.count, 16) }
      if kind == 1 { XCTAssertEqual(timestamps?.first?.presentationNTP, 100 << 32) }
      if kind == 2 { XCTAssertEqual(offsets?.first?.ticks, 3000) }
      data = nil
      timestamps = nil
      offsets = nil
      XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
    }
  }
  func testCopyRefusalIsCachedAndRecoversAfterCapacityRelease() async throws {
    let native = try publication()
    let si = try XCTUnwrap(native.si?.handle)
    let executor = InformationExecutor()
    var blocker: OpaquePointer?
    XCTAssertEqual(
      kirino_si_reserve_copied_bytes(si, kirino_si_available_copied_bytes(si), &blocker), KIRINO_OK)
    let limited = await executor.mmtEvidence(native)
    XCTAssertEqual(limited.mpt.state, .limited)
    XCTAssertNotEqual(limited.mpt.reasons & UInt32(KIRINO_ACQUISITION_REASON_LIMIT), 0)
    XCTAssertGreaterThan(limited.minimumCopyBytes, 0)
    let repeated = await executor.mmtEvidence(native)
    XCTAssertTrue(limited === repeated)
    kirino_information_bytes_release(blocker)
    let recovered = await executor.mmtEvidence(native)
    XCTAssertEqual(recovered.mpt.state, .available)
    XCTAssertEqual(recovered.mptObservations.count, 1)
  }
  func testMissingSnapshotCannotReuseAnAvailableEvidenceCache() async throws {
    let native = try publication()
    let executor = InformationExecutor()
    let available = await executor.mmtEvidence(native)
    XCTAssertEqual(available.mpt.state, .available)
    let missing = NativeInformationPublication(
      generation: native.generation, summary: native.summary,
      format: native.format, time: native.time, si: nil, clock: nil)
    for _ in 0..<2 {
      let value = await executor.mmtEvidence(missing)
      XCTAssertEqual(value.mpt.state, .limited)
      XCTAssertTrue(value.mptObservations.isEmpty)
    }
  }
  func testTSReturnsUnsupportedMMTEvidence() async throws {
    let source = fixture.deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent("acceptance/steady.ts")
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(.file(source)),
      request: .init(information: [.input, .services]))
    let evidence = await result.mmtEvidence()
    XCTAssertEqual(evidence.routes.state, .unsupported)
    XCTAssertEqual(evidence.mpt.state, .unsupported)
    XCTAssertTrue(evidence.flowBindings.isEmpty)
  }
  private func ntp(_ timestamp: UInt8) -> Data {
    var packet = [UInt8](repeating: 0, count: 100)
    packet[0] = 0x7f
    packet[1] = 2
    packet[3] = 96
    packet[4] = 0x60
    packet[9] = 56
    packet[10] = 17
    packet[12] = 1
    packet[28] = 0xff
    packet[45] = 123
    packet[47] = 123
    packet[49] = 56
    packet[52] = 0x24
    packet[92] = timestamp
    var sum: UInt32 = 56 + 17
    for offset in stride(from: 12, to: 100, by: 2) {
      sum += UInt32(packet[offset]) << 8 | UInt32(packet[offset + 1])
    }
    while sum >> 16 != 0 { sum = (sum & 0xffff) + (sum >> 16) }
    let checksum = UInt16(truncatingIfNeeded: ~sum)
    let encoded = checksum == 0 ? UInt16.max : checksum
    packet[50] = UInt8(encoded >> 8)
    packet[51] = UInt8(truncatingIfNeeded: encoded)
    return Data(packet)
  }
  func testRawClockChangesDoNotReplaceTheTypedServiceCache() async throws {
    var config = KirinoAnalysisConfig()
    config.transport = KIRINO_TRANSPORT_MMT
    var raw: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &raw), KIRINO_OK)
    let analysis = try XCTUnwrap(raw)
    defer { kirino_analysis_destroy(analysis) }
    var offset: UInt64 = 0
    func feed(_ data: Data) {
      data.withUnsafeBytes {
        XCTAssertEqual(
          kirino_analysis_feed(
            analysis, $0.bindMemory(to: UInt8.self).baseAddress,
            $0.count, offset), KIRINO_OK)
      }
      offset += UInt64(data.count)
    }
    func publication() throws -> NativeInformationPublication {
      var snapshot: OpaquePointer?
      XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &snapshot), KIRINO_OK)
      let si = try XCTUnwrap(snapshot)
      let summary = try XCTUnwrap(kirino_si_snapshot_view(si)?.pointee.acquisition)
      var format = KirinoInputInfo()
      format.source = summary.observation.source
      format.outer = KIRINO_OUTER_TLV
      format.inner = KIRINO_INNER_MMT
      format.state = KIRINO_INPUT_IDENTIFIED
      return .init(
        generation: 1, summary: summary, format: InputFormatInformation(format),
        time: RecordingTimeInformation(.init()), si: NativeSIInformation(adopting: si), clock: nil)
    }
    feed(try Data(contentsOf: fixture))
    feed(ntp(0xec))
    let executor = InformationExecutor()
    let first = try publication()
    let services = await executor.services(first)
    let clock = await executor.mmtEvidence(first)
    XCTAssertEqual(clock.ntpObservations.first?.transmitNTP, 0xec00_0000_0000_0000)
    feed(ntp(0xed))
    let second = try publication()
    XCTAssertEqual(first.summary.typed_content_revision, second.summary.typed_content_revision)
    let sharedServices = await executor.services(second)
    let changedClock = await executor.mmtEvidence(second)
    XCTAssertTrue(services === sharedServices)
    XCTAssertFalse(clock === changedClock)
    XCTAssertEqual(changedClock.ntpObservations.first?.transmitNTP, 0xed00_0000_0000_0000)
    let sameClock = await executor.mmtEvidence(second)
    XCTAssertTrue(changedClock === sameClock)
  }
}
