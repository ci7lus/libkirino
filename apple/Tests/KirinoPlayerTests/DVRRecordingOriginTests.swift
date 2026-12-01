// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRRecordingOriginTests: XCTestCase, @unchecked Sendable {
  func testEstablishedOriginSurvivesHistorySeekButNotHistoryReplacement() async throws {
    let input = try LiveInputSession(
      request: .init(
        url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let config = DVRConfiguration(
      buffers: .init(
        pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20))
    let scope = try NativeDVRScope(configuration: config, input: input)
    // Owner is retained by payloads but never started; native scope is fed directly.
    let owner = try DVRSession(configuration: config)
    var wire = InformationFixture()
    let base = dvrTransport()  // MPEG-2 video-only PMT/PCR/PES; sixteen RAPs.
    for frame in 0..<16 {
      wire.data.append(base.subdata(in: (frame * 4 * 188)..<((frame + 1) * 4 * 188)))
      if frame == 0 {
        // Real CRC-valid TOT, bracketed by frame-0/frame-1 PCRs.
        // TOT syntax differs from InformationFixture.section's extended syntax.
        wire.add(
          0x14,
          InformationFixture.crc([
            0x73, 0x70, 11, 0x9e, 0x8b, 9, 0, 1, 0xf0, 0,
          ]))
      }
    }
    XCTAssertEqual(
      wire.data.withUnsafeBytes {
        kirino_dvr_feed(
          scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
          $0.count, 0, nil)
      }, KIRINO_OK)
    let snapshot = try scope.snapshot(lifecycle: .receiving)
    let range = try XCTUnwrap(snapshot.ranges.first)
    let later = try snapshot.position(
      in: 0,
      at: .init(
        value: range.begin.time.value + 8 * 90000, timescale: 90000))

    func payload(in targetScope: NativeDVRScope, at position: DVRPosition) throws
      -> DVRPlaybackSource
    {
      var request = position.native
      var result = KirinoDVRReaderResult()
      XCTAssertEqual(
        kirino_dvr_reader_create(targetScope.handle, &request, &result, nil), KIRINO_OK)
      let reader = try XCTUnwrap(result.reader)
      return DVRPlaybackSource(
        owner: owner, input: input, scope: targetScope,
        reader: NativeDVRReader(handle: reader, scope: targetScope), requested: position,
        accessPoint: DVRPosition(result.access_point), clock: DVRClockBinding(result.clock),
        reception: .init(receptionID: 1, connectionRevision: 1))
    }
    // Feed exactly the reader's real bytes and absolute offsets. Stop at the
    // known input end rather than waiting on an unsealed reader's tail.
    func drain(_ raw: OpenedRawInput, into analysis: NativeAnalysis) throws {
      var end: UInt64 = 0
      while end < UInt64(wire.data.count) {
        guard case .bytes(let data, let offset) = raw.driver.read(4096) else {
          XCTFail("expected buffered DVR bytes")
          return
        }
        XCTAssertEqual(
          data.withUnsafeBytes {
            kirino_analysis_feed(
              analysis.handle,
              $0.bindMemory(to: UInt8.self).baseAddress, $0.count, offset)
          }, KIRINO_OK)
        end = offset + UInt64(data.count)
      }
    }
    let headPayload = try payload(in: scope, at: range.begin)
    XCTAssertEqual(headPayload.clock.native.bootstrap_begin, 0)
    let oldSource = PreparedSource(dvr: headPayload)
    let headRaw = try await oldSource.open(purpose: .dvrPlayback)
    let headAnalysis = try oldSource.mediaAnalysis(for: headRaw, transport: .ts)
    try drain(headRaw, into: headAnalysis)
    let established = try XCTUnwrap(NativeRecordingOrigin(analysis: headAnalysis.handle))
    let date = try XCTUnwrap(
      established.information.estimatedDate,
      "The head reader must establish UTC from PES, PCR and TOT")
    XCTAssertTrue(established.information.headCoverage)
    XCTAssertTrue(oldSource.adoptRecordingOrigin(established, connection: headRaw.connection))
    XCTAssertEqual(oldSource.recordingStart.estimatedDate, date)
    headRaw.driver.cancel()
    await headRaw.driver.join()

    let laterPayload = try payload(in: scope, at: later)
    XCTAssertGreaterThan(laterPayload.clock.native.bootstrap_begin, 0)
    let newSource = PreparedSource(dvr: laterPayload, retaining: oldSource)
    let laterRaw = try await newSource.open(purpose: .dvrPlayback)
    XCTAssertEqual(headRaw.sourceID, laterRaw.sourceID)
    XCTAssertEqual(headRaw.connection, laterRaw.connection)
    let seekAnalysis = try newSource.mediaAnalysis(for: laterRaw, transport: .ts)
    try drain(laterRaw, into: seekAnalysis)
    let retained = try XCTUnwrap(NativeRecordingOrigin(analysis: seekAnalysis.handle))
    XCTAssertEqual(retained.information.estimatedDate, date)
    XCTAssertEqual(retained.information.originIdentity, established.information.originIdentity)
    XCTAssertEqual(newSource.recordingStart.estimatedDate, date)
    laterRaw.driver.cancel()
    await laterRaw.driver.join()

    // Different archive: valid real bytes and service, but a foreign source/scope.
    let otherScope = try NativeDVRScope(configuration: config, input: input)
    XCTAssertEqual(
      wire.data.withUnsafeBytes {
        kirino_dvr_feed(
          otherScope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
          $0.count, 0, nil)
      }, KIRINO_OK)
    let otherSnapshot = try otherScope.snapshot(lifecycle: .receiving)
    let otherRange = try XCTUnwrap(otherSnapshot.ranges.first)
    let otherLater = try otherSnapshot.position(
      in: 0,
      at: .init(
        value: otherRange.begin.time.value + 8 * 90000, timescale: 90000))
    let foreignPayload = try payload(in: otherScope, at: otherLater)
    XCTAssertNotEqual(foreignPayload.scope.identity.id, scope.identity.id)
    let foreign = PreparedSource(dvr: foreignPayload, retaining: oldSource)
    XCTAssertNil(foreign.recordingStart.estimatedDate)
    let foreignRaw = try await foreign.open(purpose: .dvrPlayback)
    let foreignAnalysis = try foreign.mediaAnalysis(for: foreignRaw, transport: .ts)
    XCTAssertNil(NativeRecordingOrigin(analysis: foreignAnalysis.handle)?.information.estimatedDate)
    foreignRaw.driver.cancel()
    await foreignRaw.driver.join()

    // Clear preserves NativeDVRScope object, source identity and reception but
    // replaces dvrID. Thus pointer/source matching alone must not carry origin.
    let oldDVRID = laterPayload.clock.native.dvr_id
    XCTAssertEqual(kirino_dvr_clear(scope.handle, true, nil), KIRINO_OK)
    XCTAssertEqual(
      wire.data.withUnsafeBytes {
        kirino_dvr_feed(
          scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
          $0.count, UInt64(wire.data.count), nil)
      }, KIRINO_OK)
    let clearedSnapshot = try scope.snapshot(lifecycle: .receiving)
    let clearedBegin = try XCTUnwrap(clearedSnapshot.ranges.first).begin
    let clearedPayload = try payload(in: scope, at: clearedBegin)
    XCTAssertNotEqual(clearedPayload.clock.native.dvr_id, oldDVRID)
    XCTAssertEqual(clearedPayload.scope.identity.id, scope.identity.id)
    let cleared = PreparedSource(dvr: clearedPayload, retaining: oldSource)
    XCTAssertNil(cleared.recordingStart.estimatedDate)
    let clearedRaw = try await cleared.open(purpose: .dvrPlayback)
    let clearedAnalysis = try cleared.mediaAnalysis(for: clearedRaw, transport: .ts)
    XCTAssertNil(NativeRecordingOrigin(analysis: clearedAnalysis.handle)?.information.estimatedDate)
    clearedRaw.driver.cancel()
    await clearedRaw.driver.join()
  }
}
