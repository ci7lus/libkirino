// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

struct RecordingTimeState {
  private var measurement: KirinoRecordingTimeInfo?
  private var revision: UInt64 = 0
  private(set) var latest: RecordingTimeInformation?

  mutating func beginObservation(retainingMeasurement: Bool) {
    latest = nil
    if !retainingMeasurement { measurement = nil }
  }

  mutating func update(_ current: KirinoRecordingTimeInfo, sourceConsistent: Bool) {
    if !sourceConsistent || measurement?.source.value != current.source.value
      || current.reason == KIRINO_TIME_SOURCE_CHANGED
    {
      measurement = nil
    }
    if current.media_timeline_discontinuous,
      measurement?.confidence == KIRINO_DURATION_ESTIMATED
    {
      measurement = nil
    }
    if sourceConsistent, current.duration.valid,
      current.reason != KIRINO_TIME_SOURCE_CHANGED,
      measurement == nil || current.confidence.rawValue >= measurement!.confidence.rawValue
    {
      measurement = current
    }
    var selected = current
    if let measurement, measurement.confidence.rawValue >= current.confidence.rawValue {
      selected = measurement
      selected.media_timeline_discontinuous = current.media_timeline_discontinuous
      selected.time_seek_supported = current.time_seek_supported
      selected.known_seek_range = measurement.known_seek_range && current.time_seek_supported
    }
    selected.revision = revision
    let next = RecordingTimeInformation(selected)
    publish(next, selected)
  }
  /// An MMT demux opened at a seek has no time information of its own. Its
  /// timeline continues the recording's, so the measurement taken when the
  /// recording was prepared still applies.
  mutating func continueMeasurement(timeSeekSupported: Bool) {
    guard latest == nil, var selected = measurement else { return }
    selected.media_timeline_discontinuous = false
    selected.time_seek_supported = timeSeekSupported
    selected.known_seek_range = selected.known_seek_range && timeSeekSupported
    selected.revision = revision
    publish(RecordingTimeInformation(selected), selected)
  }
  private mutating func publish(_ next: RecordingTimeInformation, _ value: KirinoRecordingTimeInfo)
  {
    var selected = value
    if next != latest {
      revision += 1
      selected.revision = revision
      latest = RecordingTimeInformation(selected)
    }
  }
}

public struct RecordingTimeInformation: Sendable, Equatable {
  public enum Confidence: Sendable, Equatable { case unknown, estimated, confirmed }
  public enum Basis: Sendable, Equatable { case none, continuousMedia, boundedEndpoints }
  public enum Reason: Sendable, Equatable {
    case none, noTimestamps, incomplete, discontinuity, unverifiedInput, unsupportedInput
    case rangeUnavailable, byteLimit, readLimit, deadline, cancelled, ioFailure, sourceChanged,
      resourceLimit
  }
  public let sourceID: PlaybackSourceID
  public let revision: UInt64
  public let headObservation: AcquisitionIdentity
  public let tailObservation: AcquisitionIdentity?
  public let duration: PlaybackTime?
  public let observedStart: PlaybackTime?
  public let observedEnd: PlaybackTime?
  public let confidence: Confidence
  public let basis: Basis
  public let reason: Reason
  /// True when current playback timestamps cannot be compared with the recording origin.
  /// This is independent of the reason that total duration is unknown.
  public let mediaTimelineDiscontinuous: Bool
  public let originObserved: Bool
  public let completeInput: Bool
  public let observedBegin: UInt64
  public let observedEndOffset: UInt64
  public let readBytes: UInt64
  public let readCount: UInt64
  public let elapsedMilliseconds: UInt32
  public let knownSeekRange: SeekTimeRange?
  init(_ native: KirinoRecordingTimeInfo) {
    sourceID = PlaybackSourceID(value: native.source.value)
    revision = native.revision
    headObservation = AcquisitionIdentity(native.head_observation)
    tailObservation =
      native.tail_observation.acquisition_epoch == 0
      ? nil : AcquisitionIdentity(native.tail_observation)
    func time(_ t: KirinoTime) -> PlaybackTime? {
      t.valid && t.timescale > 0
        ? PlaybackTime(value: t.value, timescale: t.timescale, epoch: t.epoch) : nil
    }
    duration = time(native.duration)
    observedStart = time(native.observed_start)
    observedEnd = time(native.observed_end)
    confidence =
      native.confidence == KIRINO_DURATION_CONFIRMED
      ? .confirmed : native.confidence == KIRINO_DURATION_ESTIMATED ? .estimated : .unknown
    basis =
      native.basis == KIRINO_TIME_CONTINUOUS_MEDIA
      ? .continuousMedia
      : native.basis == KIRINO_TIME_BOUNDED_ENDPOINTS ? .boundedEndpoints : .none
    switch native.reason {
    case KIRINO_TIME_NO_REASON: reason = .none
    case KIRINO_TIME_NO_TIMESTAMPS: reason = .noTimestamps
    case KIRINO_TIME_INCOMPLETE: reason = .incomplete
    case KIRINO_TIME_DISCONTINUITY: reason = .discontinuity
    case KIRINO_TIME_UNVERIFIED_INPUT: reason = .unverifiedInput
    case KIRINO_TIME_UNSUPPORTED_INPUT: reason = .unsupportedInput
    case KIRINO_TIME_RANGE_UNAVAILABLE: reason = .rangeUnavailable
    case KIRINO_TIME_BYTE_LIMIT: reason = .byteLimit
    case KIRINO_TIME_READ_LIMIT: reason = .readLimit
    case KIRINO_TIME_DEADLINE: reason = .deadline
    case KIRINO_TIME_CANCELLED: reason = .cancelled
    case KIRINO_TIME_SOURCE_CHANGED: reason = .sourceChanged
    case KIRINO_TIME_RESOURCE_LIMIT: reason = .resourceLimit
    default: reason = .ioFailure
    }
    mediaTimelineDiscontinuous = native.media_timeline_discontinuous
    originObserved = native.origin_observed
    completeInput = native.complete_input
    observedBegin = native.observed_begin
    observedEndOffset = native.observed_end_offset
    readBytes = native.read_bytes
    readCount = native.read_count
    elapsedMilliseconds = native.elapsed_milliseconds
    if native.known_seek_range, let start = observedStart, let end = observedEnd {
      knownSeekRange = SeekTimeRange(
        evidence: basis == .boundedEndpoints ? .boundedEndpoints : .observedMedia,
        start: start, end: end)
    } else {
      knownSeekRange = nil
    }
  }
}
