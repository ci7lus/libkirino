// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge

public struct PlaybackBufferConfiguration: Sendable, Equatable {
  public let pastBufferBytes, futureBufferBytes: Int
  public init(pastBufferBytes: Int, futureBufferBytes: Int) {
    self.pastBufferBytes = pastBufferBytes
    self.futureBufferBytes = futureBufferBytes
  }
}
public struct DVRResourceLimits: Sendable {
  public var maxTotalBytes: Int
  public var indexBytes = 2 * 1024 * 1024
  public var indexEntries: Int? = nil
  public var bootstrapBytes = 1024 * 1024
  public var readers = 4
  public var readerBytes = 262144
  public var jobs = 4
  public var exportPinBytes = 16 * 1024 * 1024
  public var writerQueueBytes: Int
  public var snapshotBytes = 2 * 1024 * 1024
  public init(maxTotalBytes: Int = 128 * 1024 * 1024) {
    self.maxTotalBytes = maxTotalBytes
    writerQueueBytes = max(1024 * 1024, Self.liveQueueBytes(for: maxTotalBytes))
  }

  static func liveQueueBytes(for totalBytes: Int) -> Int {
    min(4 * 1024 * 1024, totalBytes / 16)
  }

  public func recommended(for buffers: PlaybackBufferConfiguration) throws -> DVRResourceLimits {
    var copy = self
    var native = try DVRConfiguration(buffers: buffers, resourceLimits: self).nativeLimits(
      ignoringTotal: true)
    var total: UInt64 = 0
    var detail = KirinoDVRFailureDetail()
    let result = kirino_dvr_recommended_total_bytes(&native, &total, &detail)
    try checkDVRResult(result, operation: .configuration, stage: .configuration, detail: detail)
    guard let bytes = Int(exactly: total) else {
      throw DVRFailure.precondition(
        .invalidConfiguration, operation: .configuration, stage: .configuration)
    }
    copy.maxTotalBytes = bytes
    return copy
  }
}
public struct DVRConfiguration: Sendable {
  public let buffers: PlaybackBufferConfiguration
  public let resourceLimits: DVRResourceLimits
  public init(buffers: PlaybackBufferConfiguration, resourceLimits: DVRResourceLimits = .init()) {
    self.buffers = buffers
    self.resourceLimits = resourceLimits
  }
  var native: KirinoDVRLimits {
    get throws {
      var limits = try nativeLimits()
      var detail = KirinoDVRFailureDetail()
      let result = kirino_dvr_validate_limits(&limits, &detail)
      if result == KIRINO_INVALID_DATA {
        throw DVRFailure.precondition(
          .invalidConfiguration, operation: .configuration, stage: .configuration)
      }
      try checkDVRResult(result, operation: .configuration, stage: .configuration, detail: detail)
      return limits
    }
  }
  func nativeLimits(ignoringTotal: Bool = false) throws -> KirinoDVRLimits {
    func convert(_ value: Int) throws -> UInt64 {
      guard let converted = UInt64(exactly: value) else {
        throw DVRFailure.precondition(
          .invalidConfiguration, operation: .configuration, stage: .configuration)
      }
      return converted
    }
    let l = resourceLimits
    return try KirinoDVRLimits(
      max_total_bytes: ignoringTotal ? 0 : convert(l.maxTotalBytes),
      max_past_bytes: convert(buffers.pastBufferBytes),
      max_future_bytes: convert(buffers.futureBufferBytes),
      max_index_bytes: convert(l.indexBytes),
      max_index_entries: l.indexEntries.map(convert) ?? KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES,
      max_bootstrap_bytes: convert(l.bootstrapBytes),
      max_readers: convert(l.readers), max_reader_bytes: convert(l.readerBytes),
      max_jobs: convert(l.jobs), max_export_pin_bytes: convert(l.exportPinBytes),
      max_writer_queue_bytes: convert(l.writerQueueBytes),
      max_snapshot_bytes: convert(l.snapshotBytes))
  }
}
public enum DVRAvailability: Sendable, Equatable { case disabled, enabled }
public enum DVRLifecycle: Sendable, Equatable {
  case idle, starting, receiving, finishing, finished, cancelling, cancelled, failed
}
public enum DVRWindowState: Sendable, Equatable { case rolling, active, sealed }
public struct DVRReason: RawRepresentable, Sendable, Equatable {
  public let rawValue: UInt32
  public init(rawValue: UInt32) { self.rawValue = rawValue }
  init(_ reason: KirinoDVRReason) { rawValue = reason.rawValue }
  public static let available = Self(KIRINO_DVR_AVAILABLE)
  public static let disabled = Self(KIRINO_DVR_DISABLED)
  public static let futureLimit = Self(KIRINO_DVR_FUTURE_LIMIT)
  public static let insufficientBootstrap = Self(KIRINO_DVR_INSUFFICIENT_BOOTSTRAP)
}
public struct DVRPosition: @unchecked Sendable, Equatable {
  let native: KirinoDVRPosition
  init(_ native: KirinoDVRPosition) { self.native = native }
  public var sourceID: PlaybackSourceID { .init(value: native.source.value) }
  /// Whether the history retains MMT/TLV rather than TS.
  public var isTLV: Bool { native.transport == KIRINO_DVR_TRANSPORT_TLV }
  /// TS positions count 90 kHz; TLV positions keep the parser's timescale.
  public var time: PlaybackTime {
    isTLV
      ? .init(value: native.tlv.pts, timescale: native.timescale, epoch: native.timeline_epoch)
      : .init(value: native.ts.pts90k, timescale: 90000, epoch: native.timeline_epoch)
  }
  /// A time-only request in the same history scope, floored onto its clock.
  func at(_ time: CMTime) -> DVRPosition? {
    var position = native
    let scale = isTLV ? native.timescale : 90000
    guard time.isNumeric, scale > 0 else { return nil }
    let ticks = CMTimeConvertScale(time, timescale: scale, method: .roundTowardNegativeInfinity)
    guard ticks.isNumeric else { return nil }
    if isTLV {
      position.tlv.pts = ticks.value
      position.tlv.tlv_offset = UInt64.max
    } else {
      position.ts.pts90k = ticks.value
      position.ts.pes_offset = UInt64.max
    }
    return DVRPosition(position)
  }
  public static func == (a: Self, b: Self) -> Bool {
    guard
      a.native.dvr_id == b.native.dvr_id && a.native.source.value == b.native.source.value
        && a.native.timeline_epoch == b.native.timeline_epoch
        && a.native.service.value == b.native.service.value
        && a.native.index_revision == b.native.index_revision
        && a.native.transport == b.native.transport
    else { return false }
    if a.isTLV {
      return a.native.timescale == b.native.timescale && a.native.tlv.pts == b.native.tlv.pts
        && a.native.tlv.tlv_offset == b.native.tlv.tlv_offset
    }
    return a.native.ts.pts90k == b.native.ts.pts90k
      && a.native.ts.pes_offset == b.native.ts.pes_offset
  }
}
public struct DVRRange: Sendable, Equatable {
  public let begin, end: DVRPosition
  /// Combines positions from the same DVR history interval. The end is exclusive.
  /// Export checks the positions against the current retained history.
  public init(begin: DVRPosition, end: DVRPosition) {
    self.begin = begin
    self.end = end
  }
  init(_ value: KirinoDVRRange) {
    self.init(begin: .init(value.begin), end: .init(value.end))
  }
  var native: KirinoDVRRange { .init(begin: begin.native, end: end.native) }
}
public struct DVRClockBinding: @unchecked Sendable {
  let native: KirinoDVRClockBinding
  init(_ native: KirinoDVRClockBinding) { self.native = native }
  var isTLV: Bool { native.transport == KIRINO_DVR_TRANSPORT_TLV }
  /// The requested presentation time on the reader's timeline.
  var target: CMTime {
    isTLV
      ? CMTime(value: native.tlv.target.value, timescale: native.tlv.target.timescale)
      : CMTime(value: native.target_pts90k, timescale: 90000)
  }
  /// The history index timeline a TLV reader's demux continues.
  var mmtTimelineOrigin: Int64? {
    isTLV && native.tlv.has_timeline_origin ? native.tlv.timeline_origin_us : nil
  }
  /// The TS program a TS reader selects; a TLV reader keeps the session's selector.
  var tsServiceID: UInt16? { isTLV ? nil : native.ts_service_id }
}
public struct DVRSnapshot: Sendable {
  let owner: NativeDVRSnapshot?
  public let availability: DVRAvailability
  public let lifecycle: DVRLifecycle
  public let window: DVRWindowState
  public let reason: DVRReason
  public let ranges: [DVRRange]
  public let rangesComplete: Bool
  public let retainedBegin, retainedEnd, usedBytes, reservedBytes, peakBytes: UInt64
  public func position(in rangeIndex: Int, at time: PlaybackTime) throws -> DVRPosition {
    guard let owner, rangeIndex >= 0, rangeIndex < ranges.count else {
      throw DVRFailure.precondition(.unavailable, operation: .position, stage: .position)
    }
    var value = KirinoDVRPosition()
    let t = KirinoTime(
      value: time.value, timescale: time.timescale, epoch: time.epoch, valid: time.valid)
    var detail = KirinoDVRFailureDetail()
    let result = kirino_dvr_position(owner.handle, rangeIndex, t, &value, &detail)
    try checkDVRResult(result, operation: .position, stage: .position, detail: detail)
    return DVRPosition(value)
  }
}
public enum DVRRecordingStart: Sendable {
  case liveEdge
  case position(DVRPosition)
}
public struct TSWriteOptions: Sendable {
  public let synchronizeToStorage: Bool
  public init(synchronizeToStorage: Bool = false) {
    self.synchronizeToStorage = synchronizeToStorage
  }
}
public struct DVRCancellationResult: Sendable {
  public let snapshot: DVRSnapshot
  public let jobs: [TSWriteResult]
}
