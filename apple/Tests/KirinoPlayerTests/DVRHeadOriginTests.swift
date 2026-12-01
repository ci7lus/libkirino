// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRHeadOriginTests: XCTestCase, @unchecked Sendable {
  func testPreparedDVRAnalysisRefreshesOwnerOriginAfterLateTOT() async throws {
    let input = try LiveInputSession(
      request: .init(
        url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let configuration = DVRConfiguration(
      buffers: .init(
        pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20))
    let scope = try NativeDVRScope(configuration: configuration, input: input)
    let owner = try DVRSession(configuration: configuration)
    var head = InformationFixture()
    for _ in 0..<3 { head.add(0x1fff, []) }
    head.data.append(dvrTransport())
    func feed(_ bytes: Data, at offset: UInt64) {
      XCTAssertEqual(
        bytes.withUnsafeBytes {
          kirino_dvr_feed(
            scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
            $0.count, offset, nil)
        }, KIRINO_OK)
    }
    feed(head.data, at: 0)
    let snapshot = try scope.snapshot(lifecycle: .receiving)
    let requested = try XCTUnwrap(snapshot.ranges.first).begin
    var position = requested.native
    var receipt = KirinoDVRReaderResult()
    XCTAssertEqual(kirino_dvr_reader_create(scope.handle, &position, &receipt, nil), KIRINO_OK)
    let reader = NativeDVRReader(handle: try XCTUnwrap(receipt.reader), scope: scope)
    XCTAssertGreaterThan(receipt.clock.bootstrap_begin, 0)
    XCTAssertEqual(snapshot.retainedBegin, 0)
    let payload = DVRPlaybackSource(
      owner: owner, input: input, scope: scope,
      reader: reader, requested: requested, accessPoint: DVRPosition(receipt.access_point),
      clock: DVRClockBinding(receipt.clock), reception: .init(receptionID: 1, connectionRevision: 1)
    )
    let prepared = PreparedSource(dvr: payload)
    let opened = try await prepared.open(purpose: .dvrPlayback)
    let analysis = try prepared.mediaAnalysis(for: opened, transport: .ts)
    defer { opened.driver.cancel() }

    // Bound only this test's demux input to bytes already stored. The real
    // DVR owner stays open so TOT can arrive after demux initialization.
    let window = DVRMetadataOpenWindow(
      reader: reader,
      begin: receipt.clock.bootstrap_begin, end: UInt64(head.data.count))
    var source = window.source
    var inputConfig = KirinoInputConfig()
    inputConfig.identity = scope.identity.handle
    var classified: OpaquePointer?
    XCTAssertEqual(kirino_input_create(&source, &inputConfig, &classified), KIRINO_OK)
    let nativeInput = try XCTUnwrap(classified)
    defer {
      kirino_input_release(nativeInput)
      withExtendedLifetime(window) {}
    }
    var config = KirinoDemuxConfig()
    config.selection = PlaybackServiceSelector.ts(serviceID: receipt.clock.ts_service_id).native
    config.observer = analysis.handle
    config.max_prepare_bytes = 1 << 20
    config.max_prepare_milliseconds = 1000
    var demux: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    let status = withUnsafePointer(to: &receipt.clock) {
      config.dvr_clock = $0
      return kirino_demux_open_input(nativeInput, &config, &demux, &report)
    }
    XCTAssertEqual(status, KIRINO_OK)
    let nativeDemux = try XCTUnwrap(demux)
    defer { kirino_demux_destroy(nativeDemux) }
    var identified = KirinoInputInfo()
    kirino_input_info(nativeInput, &identified)
    XCTAssertEqual(identified.source.value, scope.identity.id.value)
    XCTAssertGreaterThan(identified.observed_begin, 0)
    analysis.refreshRecordingOrigin()
    let before = try XCTUnwrap(NativeRecordingOrigin(analysis: analysis.handle))
    XCTAssertNil(before.information.estimatedDate)

    var late = InformationFixture()
    late.add(
      0x14,
      InformationFixture.crc([
        0x73, 0x70, 11, 0x9e, 0x8b, 9, 0, 0x17, 0xf0, 0,
      ]))
    // The next generated frame follows the initial sixteen continuity
    // counters and brackets TOT with PCR at sixteen and seventeen seconds.
    late.data.append(dvrShiftedTimestamps(dvrTransport(), ticks: 16 * 90000).prefix(4 * 188))
    feed(late.data, at: UInt64(head.data.count))
    analysis.refreshRecordingOrigin()
    let origin = try XCTUnwrap(NativeRecordingOrigin(analysis: analysis.handle))
    XCTAssertNotNil(origin.information.estimatedDate)
    XCTAssertTrue(origin.information.headCoverage)
    XCTAssertEqual(origin.information.sourceID, scope.identity.id)
    XCTAssertEqual(origin.information.serviceID, PlaybackServiceID(receipt.clock.service))
    XCTAssertTrue(prepared.adoptRecordingOrigin(origin, connection: opened.connection))
    XCTAssertEqual(prepared.recordingStart, origin.information)

    var query = KirinoRecordingOriginView()
    XCTAssertEqual(kirino_analysis_query_recording_origin(analysis.handle, &query), KIRINO_OK)
    var summary = KirinoAcquisitionSummary()
    XCTAssertEqual(kirino_analysis_query(analysis.handle, &summary), KIRINO_OK)
    let publication = NativeInformationPublication(
      generation: 1, summary: summary,
      format: InputFormatInformation(.init()), time: RecordingTimeInformation(.init()),
      si: nil, clock: nil, origin: origin, recordingStart: RecordingStartInformation(query),
      connection: opened.connection)
    XCTAssertEqual(publication.recordingStart, prepared.recordingStart)
    XCTAssertEqual(publication.origin?.information, publication.recordingStart)
  }
}

private final class DVRMetadataOpenWindow {
  private let reader: NativeDVRReader
  private var cursor: UInt64
  private let end: UInt64
  init(reader: NativeDVRReader, begin: UInt64, end: UInt64) {
    self.reader = reader
    cursor = begin
    self.end = end
  }
  private var upstream: KirinoSource { kirino_dvr_reader_source(reader.handle) }
  var source: KirinoSource {
    KirinoSource(
      context: Unmanaged.passUnretained(self).toOpaque(),
      info: { context in
        let value = Unmanaged<DVRMetadataOpenWindow>.fromOpaque(context!).takeUnretainedValue()
        return KirinoSourceInfo(finite: true, seekable: true, length_known: true, length: value.end)
      },
      read: { context, bytes, maximum in
        let value = Unmanaged<DVRMetadataOpenWindow>.fromOpaque(context!).takeUnretainedValue()
        guard value.cursor < value.end else {
          return KirinoReadResult(status: KIRINO_END, count: 0, physical_offset: value.end)
        }
        let source = value.upstream
        let result = source.read!(
          source.context, bytes, min(maximum, Int(value.end - value.cursor)))
        if result.status == KIRINO_OK {
          value.cursor = result.physical_offset + UInt64(result.count)
        }
        return result
      },
      seek: { context, offset, whence in
        let value = Unmanaged<DVRMetadataOpenWindow>.fromOpaque(context!).takeUnretainedValue()
        let source = value.upstream
        let result = source.seek!(source.context, offset, whence)
        if result.status == KIRINO_OK { value.cursor = UInt64(result.actual_offset) }
        return result
      },
      cancel: { context in
        let value = Unmanaged<DVRMetadataOpenWindow>.fromOpaque(context!).takeUnretainedValue()
        let source = value.upstream
        source.cancel?(source.context)
      },
      retain: { context in
        _ = Unmanaged<DVRMetadataOpenWindow>.fromOpaque(context!).retain()
      },
      release: { context in
        Unmanaged<DVRMetadataOpenWindow>.fromOpaque(context!).release()
      })
  }
}
