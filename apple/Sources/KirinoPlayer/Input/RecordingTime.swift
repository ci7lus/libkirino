// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

struct RecordingTimeState {
  private var measurement = KirinoRecordingTimeInfo()
  private var revision: UInt64 = 0
  private(set) var latest: RecordingTimeInformation?

  mutating func beginObservation(retainingMeasurement: Bool) {
    latest = nil
    if !retainingMeasurement { measurement = .init() }
  }

  mutating func update(_ current: KirinoRecordingTimeInfo, sourceConsistent: Bool) {
    let selected = kirino_recording_time_select_measurement(&measurement, current, sourceConsistent)
    publish(selected)
  }
  /// An MMT demux opened at a seek has no time information of its own. Its
  /// timeline continues the recording's, so the measurement taken when the
  /// recording was prepared still applies.
  mutating func continueMeasurement(timeSeekSupported: Bool) {
    guard latest == nil, measurement.duration.valid else { return }
    publish(kirino_recording_time_continue_measurement(measurement, timeSeekSupported))
  }
  private mutating func publish(_ value: KirinoRecordingTimeInfo) {
    var selected = value
    selected.revision = revision
    if RecordingTimeInformation(selected) != latest {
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
  /// Whether only the observed end and the read counters, which move with every read, differ.
  func differsOnlyInReadProgress(from other: Self) -> Bool {
    sourceID == other.sourceID && headObservation == other.headObservation
      && tailObservation == other.tailObservation && duration == other.duration
      && observedStart == other.observedStart
      && (observedEnd == nil) == (other.observedEnd == nil)
      && confidence == other.confidence && basis == other.basis && reason == other.reason
      && mediaTimelineDiscontinuous == other.mediaTimelineDiscontinuous
      && originObserved == other.originObserved && completeInput == other.completeInput
      && observedBegin == other.observedBegin && knownSeekRange == other.knownSeekRange
  }
}
