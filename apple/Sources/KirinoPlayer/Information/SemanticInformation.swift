// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import Foundation
import KirinoAppleBridge

enum SemanticInformation {
  static func input(_ value: InputInformationSnapshot) -> InputInformationValue {
    .init(
      state: value.state, format: value.format, finite: value.capabilities?.finite,
      reopenable: value.capabilities?.reopenable, byteLength: value.capabilities?.byteLength,
      byteSeek: value.capabilities?.byteSeek, timeSeek: value.capabilities?.timeSeek,
      identityEvidence: value.capabilities?.identityEvidence,
      recordingTime: value.recordingTime.map(RecordingTimeValue.init),
      recordingStart: RecordingStartValue(value.recordingStart),
      serviceSelection: value.selection.acquisition,
      selectedService: value.selection.selectedService)
  }
  static func tracks(
    _ value: TrackInformationSnapshot, contents: [TrackContent],
    storage: InformationStorage? = nil
  ) -> TrackInformationValue {
    .init(
      state: value.state, tracks: contents,
      audioSelection: .init(value.audioSelection), videoSelection: .init(value.videoSelection),
      storage: storage)
  }
  static func services(_ value: ServiceInformationSnapshot, sharing old: ServiceContentValue? = nil)
    -> ServiceContentValue
  {
    ServiceContentValue(value, sharing: old)
  }
  static func offset(_ bound: PlaybackTime, from time: PlaybackTime) -> PlaybackTime? {
    guard bound.valid, time.valid else { return nil }
    let a = CMTimeConvertScale(bound.cmTime, timescale: 1_000_000, method: .roundHalfAwayFromZero)
    let b = CMTimeConvertScale(time.cmTime, timescale: 1_000_000, method: .roundHalfAwayFromZero)
    guard a.isNumeric, b.isNumeric else { return nil }
    let (delta, overflow) = a.value.subtractingReportingOverflow(b.value)
    return overflow ? nil : PlaybackTime(value: delta, timescale: 1_000_000)
  }
  static func program(_ value: PresentedProgramInformation, frozen: Bool = false)
    -> PresentedProgramValue
  {
    .init(
      provenance: value.identity.map(InformationProvenance.init), frozen: frozen,
      state: value.state, reason: value.reason, programAcquisition: value.programAcquisition,
      programAcquisitionReasons: value.programAcquisitionReasons,
      sourceOriginProven: value.sourceOriginProven,
      programSource: value.programSource, programSubject: value.programSubject,
      utcLowerOffset: offset(value.utcLower, from: value.presented),
      utcUpperOffset: offset(value.utcUpper, from: value.presented),
      validBegin: value.validBegin, validEnd: value.validEnd,
      present: value.present.map(BroadcastProgramContent.init),
      following: value.following.map(BroadcastProgramContent.init))
  }
  static func caption(
    _ value: AppliedCaptionSnapshot, output: CaptionOutputID,
    frozen: Bool = false
  ) -> CaptionInformationValue {
    .init(
      activity: value.activity, routeRevision: value.routeRevision,
      output: output, provenance: value.identity.map(InformationProvenance.init), frozen: frozen,
      caption: .init(value.caption), superimpose: .init(value.superimpose), image: value.image,
      target: value.geometry?.target, geometry: value.geometry)
  }
  static func acquisition(_ value: KirinoAcquisitionSummary) -> AcquisitionDetailsValue {
    func item(_ x: KirinoAcquisitionItem) -> AcquisitionValue {
      .init(state: .init(x), reasons: x.reasons)
    }
    return .init(
      inventory: item(value.inventory), components: item(value.components),
      services: item(value.services),
      events: item(value.events), clock: item(value.clock), clockMapping: item(value.clock_mapping),
      finished: value.finished, terminalCode: Int32(value.terminal_status.rawValue))
  }
  static func sameImage(_ a: CaptionImage?, _ b: CaptionImage?) -> Bool {
    if a === b { return true }
    guard let a, let b, a.fontFallbackDiagnostics == b.fontFallbackDiagnostics,
      a.size == b.size, a.regions.count == b.regions.count
    else { return false }
    return zip(a.regions, b.regions).allSatisfy { x, y in
      guard x.rect == y.rect else { return false }
      if x.image === y.image { return true }
      guard x.image.width == y.image.width, x.image.height == y.image.height,
        x.image.bitsPerComponent == y.image.bitsPerComponent,
        x.image.bitsPerPixel == y.image.bitsPerPixel, x.image.bytesPerRow == y.image.bytesPerRow,
        x.image.bitmapInfo == y.image.bitmapInfo,
        let xd = x.image.dataProvider?.data, let yd = y.image.dataProvider?.data
      else { return false }
      let sameSpace: Bool
      switch (x.image.colorSpace, y.image.colorSpace) {
      case (nil, nil): sameSpace = true
      case (let a?, let b?): sameSpace = CFEqual(a, b)
      default: sameSpace = false
      }
      return sameSpace && CFEqual(xd, yd)
    }
  }
  static func equal(_ lhs: InformationValue, _ rhs: InformationValue) -> Bool {
    switch (lhs, rhs) {
    case (.input(let a), .input(let b)): return a == b
    case (.tracks(let a), .tracks(let b)): return a == b
    case (.services(let a), .services(let b)): return a == b
    case (.presentedProgram(let a), .presentedProgram(let b)): return a == b
    case (.captionContent(let a), .captionContent(let b)): return a == b
    case (.caption(let x, let a), .caption(let y, let b)): return x == y && a == b
    case (.acquisitionDetails(let a), .acquisitionDetails(let b)): return a == b
    case (.progress(var a), .progress(var b)):
      a.revision = 0
      b.revision = 0
      return a == b
    default: return false
    }
  }
}
