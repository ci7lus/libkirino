// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class SemanticInformationTests: XCTestCase {
  func testMMTSourcePointPreservesNTPTimestamp() {
    var native = KirinoMMTSourcePoint()
    native.ntp32_32 = 0x8123_4567_89AB_CDEF
    XCTAssertEqual(MMTSourcePoint(native).ntpTimestamp, native.ntp32_32)
  }

  func testTrackContentIncludesSubtitleTagButNotObservationOffset() {
    func content(_ tag: UInt8?, offset: UInt64 = 0) -> TrackContent {
      TrackContent(
        PlaybackTrack(
          id: .fixture(100), kind: .caption, codec: .b62,
          observedOffset: offset, captionSubtitleTag: tag))
    }
    XCTAssertNil(content(nil).captionSubtitleTag)
    XCTAssertEqual(content(0).captionSubtitleTag, 0)
    XCTAssertNotEqual(content(nil), content(0))
    XCTAssertNotEqual(content(0), content(1))
    XCTAssertEqual(content(1), content(1, offset: 42))
  }

  func testTrackContentIncludesCodecMetadata() throws {
    func content(_ profile: Int32) throws -> TrackContent {
      var native = KirinoCodecMetadata()
      native.has_profile = true
      native.profile_id = profile
      let metadata = try XCTUnwrap(TrackCodecMetadata(native))
      return TrackContent(
        PlaybackTrack(
          id: .fixture(100), kind: .video, codec: .h264,
          codecMetadata: metadata))
    }
    XCTAssertNotEqual(try content(1), try content(2))
  }

  func testServiceSelectionChangesAreContentAndObservationChangesAreEvidence() {
    func input(_ selection: KirinoServiceSelectionInfo) -> InputInformationSnapshot {
      InputInformationSnapshot(
        stamp: .init(), state: .available, format: nil,
        capabilities: nil, recordingTime: nil, recordingStart: .unobserved,
        selection: ServiceSelectionInformation(selection))
    }
    var selected = KirinoServiceSelectionInfo()
    selected.acquisition.state = KIRINO_ACQUISITION_AVAILABLE
    selected.selected_service = KirinoServiceID(source: KirinoSourceID(value: 1), value: 1 << 40)
    selected.observation = KirinoObservationID(
      source: KirinoSourceID(value: 1), acquisition_epoch: 1)
    let first = SemanticInformation.input(input(selected))
    selected.observation.acquisition_epoch = 2
    XCTAssertEqual(first, SemanticInformation.input(input(selected)))
    selected.selected_service.value += 1
    XCTAssertNotEqual(first, SemanticInformation.input(input(selected)))
    selected.selected_service = KirinoServiceID()
    selected.acquisition.state = KIRINO_ACQUISITION_STALE
    XCTAssertNotEqual(first, SemanticInformation.input(input(selected)))
  }
  private func program(
    at pts: Int64, lower: Int64, upper: Int64,
    reason: ProgramProjectionReason = .none
  ) -> PresentedProgramInformation {
    PresentedProgramInformation(
      stamp: .init(), identity: nil, programAcquisition: .available,
      programAcquisitionReasons: 0, state: .known, reason: reason,
      presented: .init(value: pts, timescale: 1000),
      utcLower: .init(value: lower, timescale: 1000),
      utcUpper: .init(value: upper, timescale: 1000), utcUncertainty: .invalid,
      validBegin: .init(value: 0, timescale: 1000, epoch: 1),
      validEnd: .init(value: 60000, timescale: 1000, epoch: 1),
      lowerUTCWitness: nil, upperUTCWitness: nil, programObservedOffset: 0,
      sourceOriginProven: true, programSource: .ts(pid: 0x12), programSubject: .unknown,
      present: nil, following: nil)
  }
  func testEvidenceChangesDoNotChangeContent() {
    var q = KirinoAcquisitionSummary()
    let a = InputInformationSnapshot(
      stamp: .init(q), state: .unobserved,
      format: nil, capabilities: nil, recordingTime: nil, recordingStart: .unobserved,
      selection: .init(q.selection))
    q.content_revision = 100
    q.state_revision = 101
    q.clock_mapping_revision = 102
    let b = InputInformationSnapshot(
      stamp: .init(q), state: .unobserved,
      format: nil, capabilities: nil, recordingTime: nil, recordingStart: .unobserved,
      selection: .init(q.selection))
    XCTAssertEqual(SemanticInformation.input(a), SemanticInformation.input(b))
    let id = PlaybackTrackID(sourceID: PlaybackSourceID(value: 1), value: 2)
    let first = PlaybackTrack(id: id, kind: .video, codec: .mpeg2, observedOffset: 10)
    let next = PlaybackTrack(id: id, kind: .video, codec: .mpeg2, observedOffset: 100)
    XCTAssertEqual(TrackContent(first), TrackContent(next))
  }
  func testClockOffsetsAndFixedValidityDoNotMoveWithPTS() {
    let first = SemanticInformation.program(program(at: 1000, lower: 10000, upper: 11000))
    let moved = SemanticInformation.program(program(at: 2000, lower: 11000, upper: 12000))
    let tighter = SemanticInformation.program(program(at: 2000, lower: 11100, upper: 12000))
    XCTAssertEqual(first, moved)
    XCTAssertNotEqual(first, tighter)
  }
  func testSameTitleDoesNotHideQualitySelectionOrDescriptorChanges() throws {
    XCTAssertNotEqual(
      SemanticInformation.program(program(at: 1000, lower: 10000, upper: 11000)),
      SemanticInformation.program(program(at: 1000, lower: 10000, upper: 11000, reason: .conflict)))
    let pending = TrackSelectionValue(.initialVideo)
    let disabled = SelectionSnapshot(
      requested: .disabled, dualMono: nil,
      requestedRevision: 1, appliedRevision: 1, appliedTrack: nil, availability: .disabled,
      reason: nil)
    XCTAssertNotEqual(pending, TrackSelectionValue(disabled))
    var config = KirinoAnalysisConfig()
    var analysis: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &analysis), KIRINO_OK)
    let a = try XCTUnwrap(analysis)
    defer { kirino_analysis_destroy(a) }
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(a, 0, &snapshot), KIRINO_OK)
    let si = try XCTUnwrap(snapshot)
    defer { kirino_si_snapshot_release(si) }
    let storage = try XCTUnwrap(InformationStorage(si: si, bytes: 4096))
    func descriptor(_ bytes: [UInt8]) -> BroadcastDescriptor {
      bytes.withUnsafeBufferPointer { b in
        var v = KirinoSIDescriptorView()
        v.tag = 0xf1
        v.raw = b.baseAddress
        v.raw_size = b.count
        return BroadcastDescriptor(v, storage)
      }
    }
    XCTAssertNotEqual(descriptor([1, 2, 3]), descriptor([1, 2, 4]))
  }
  func testSameCaptionTextDoesNotHidePlacementOrFontFallbackChanges() throws {
    let bytes = Data([255, 0, 0, 255]) as CFData
    let provider = try XCTUnwrap(CGDataProvider(data: bytes))
    let pixel = try XCTUnwrap(
      CGImage(
        width: 1, height: 1, bitsPerComponent: 8,
        bitsPerPixel: 32, bytesPerRow: 4, space: CGColorSpaceCreateDeviceRGB(),
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent))
    func value(
      x: CGFloat, missingFamilies: Int = 0, missingGlyphs: Int = 0
    ) -> CaptionInformationValue {
      let image = CaptionImage(
        start: .invalid, end: .invalid, size: CGSize(width: 10, height: 10),
        regions: [.init(rect: CGRect(x: x, y: 0, width: 1, height: 1), image: pixel)],
        fontFallbackDiagnostics: .init(
          missingFontFamilies: missingFamilies, missingFontGlyphs: missingGlyphs))
      let receipt = AppliedCaptionSnapshot(
        scope: .init(generation: 1, revision: 0),
        sequence: 1, image: image, position: nil)
      return SemanticInformation.caption(receipt, output: .normal)
    }
    XCTAssertEqual(value(x: 0), value(x: 0))
    XCTAssertNotEqual(value(x: 0), value(x: 1))
    let fallback = value(x: 0, missingFamilies: 2, missingGlyphs: 3)
    XCTAssertEqual(fallback, value(x: 0, missingFamilies: 2, missingGlyphs: 3))
    XCTAssertNotEqual(fallback, value(x: 0, missingFamilies: 3, missingGlyphs: 3))
    XCTAssertNotEqual(fallback, value(x: 0, missingFamilies: 2, missingGlyphs: 2))
  }
  func testCompositeFontFallbackCountsSaturateIndependently() throws {
    let first = CaptionImage(
      start: .invalid, end: .invalid, size: CGSize(width: 10, height: 10), regions: [],
      fontFallbackDiagnostics: .init(missingFontFamilies: Int.max, missingFontGlyphs: 2))
    let second = CaptionImage(
      start: .invalid, end: .invalid, size: first.size, regions: [],
      fontFallbackDiagnostics: .init(missingFontFamilies: 1, missingFontGlyphs: 4))
    let combined = try XCTUnwrap(CaptionImage(combining: [first, second]))
    XCTAssertEqual(combined.fontFallbackDiagnostics.missingFontFamilies, Int.max)
    XCTAssertEqual(combined.fontFallbackDiagnostics.missingFontGlyphs, 6)
  }
  func testRetransmittedVersionAndOffsetsShareTheSameServiceContent() throws {
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    var raw: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &raw), KIRINO_OK)
    let analysis = try XCTUnwrap(raw)
    defer { kirino_analysis_destroy(analysis) }
    var fixture = InformationFixture()
    fixture.headers()
    fixture.events()
    XCTAssertEqual(fixture.feed(analysis, offset: 0), KIRINO_OK)
    func snapshot() throws -> ServiceContentValue {
      var handle: OpaquePointer?
      XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &handle), KIRINO_OK)
      let si = try XCTUnwrap(handle)
      defer { kirino_si_snapshot_release(si) }
      return SemanticInformation.services(SIValueProjector.services(si))
    }
    let before = try snapshot()
    var next = InformationFixture()
    next.continuity = fixture.continuity
    next.events(version: 1)
    XCTAssertEqual(next.feed(analysis, offset: UInt64(fixture.data.count)), KIRINO_OK)
    let after = try snapshot()
    XCTAssertFalse(before.programs.isEmpty)
    XCTAssertEqual(before.programs, after.programs)
    XCTAssertEqual(before.services, after.services)
  }
}
