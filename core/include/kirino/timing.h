/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_TIMING_H
#define KIRINO_TIMING_H
#include "analysis.h"
#include "recording.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
  KIRINO_DURATION_UNKNOWN,
  KIRINO_DURATION_ESTIMATED,
  KIRINO_DURATION_CONFIRMED
} KirinoDurationConfidence;

typedef enum {
  KIRINO_TIME_NO_BASIS,
  KIRINO_TIME_CONTINUOUS_MEDIA,
  KIRINO_TIME_BOUNDED_ENDPOINTS
} KirinoRecordingTimeBasis;

typedef enum {
  KIRINO_TIME_NO_REASON,
  KIRINO_TIME_NO_TIMESTAMPS,
  KIRINO_TIME_INCOMPLETE,
  KIRINO_TIME_DISCONTINUITY,
  KIRINO_TIME_UNVERIFIED_INPUT,
  KIRINO_TIME_UNSUPPORTED_INPUT,
  KIRINO_TIME_RANGE_UNAVAILABLE,
  KIRINO_TIME_BYTE_LIMIT,
  KIRINO_TIME_READ_LIMIT,
  KIRINO_TIME_DEADLINE,
  KIRINO_TIME_CANCELLED,
  KIRINO_TIME_IO_FAILURE,
  KIRINO_TIME_SOURCE_CHANGED,
  KIRINO_TIME_RESOURCE_LIMIT
} KirinoRecordingTimeReason;

typedef struct {
  KirinoSourceID source;
  KirinoObservationID head_observation, tail_observation;
  uint64_t revision;
  KirinoTime duration, observed_start, observed_end;
  KirinoDurationConfidence confidence;
  KirinoRecordingTimeBasis basis;
  KirinoRecordingTimeReason reason;
  bool known_seek_range, time_seek_supported, origin_observed, complete_input;
  /* Current sequential observer has invalid or discontinuous media timing.
   * Independent duration-probe failures and explicit seeks do not set this. */
  bool media_timeline_discontinuous;
  uint64_t observed_begin, observed_end_offset, read_bytes, read_count;
  uint32_t elapsed_milliseconds;
  KirinoStatus probe_status;
} KirinoRecordingTimeInfo;

/* Merge a measurement with the latest acquisition's continuity and seek
 * evidence. Zero-initialize retained before an unrelated observation. */
KirinoRecordingTimeInfo kirino_recording_time_select_measurement(KirinoRecordingTimeInfo *retained,
                                                                 KirinoRecordingTimeInfo current,
                                                                 bool source_consistent);
/* Continue a retained measurement when the reopened reader has no own
 * measurement and shares the same timeline. */
KirinoRecordingTimeInfo kirino_recording_time_continue_measurement(KirinoRecordingTimeInfo retained,
                                                                   bool time_seek_supported);

typedef struct {
  uint64_t byte_length, byte_delta, interval_us;
  int64_t anchor_offset;
  KirinoTime anchor_pts, origin, duration;
  KirinoDurationConfidence duration_confidence;
  bool timeline_discontinuous;
} KirinoRecordingSeekEvidence;

typedef struct {
  uint64_t offset, read_allowance;
} KirinoRecordingSeekPlan;

typedef struct {
  uint64_t offset;
  double bytes_per_second;
} KirinoRecordingByteEstimate;

/* The caller supplies an anchor and rate qualified for the current scope.
 * Invalid or discontinuous local evidence falls back to a measured duration. */
bool kirino_recording_seek_available(const KirinoRecordingSeekEvidence *);
/* Seeks accept elapsed times in epoch zero, before any known duration.
 * With a backoff, the offset starts that much earlier and the allowance
 * covers the estimated span to the corresponding later position. */
KirinoStatus kirino_recording_seek_plan(const KirinoRecordingSeekEvidence *, KirinoTime elapsed,
                                        const KirinoTime *backoff, KirinoRecordingSeekPlan *);
/* Estimates a point for an independent byte reader, clamped to the input.
 * Elapsed zero is estimated from the evidence just like any other point. */
KirinoStatus kirino_recording_seek_estimate(const KirinoRecordingSeekEvidence *,
                                            double elapsed_seconds, KirinoRecordingByteEstimate *);

/* Shared bounded acquisition policy. Byte counts include supported TS framing;
 * callback budget includes header rereads, separately from endpoint windows. */
enum {
  KIRINO_RECORDING_INITIAL_TAIL_BYTES = 1024 * 1024,
  KIRINO_RECORDING_ENDPOINT_BYTES = 16 * 1024 * 1024,
  KIRINO_RECORDING_PROBE_BYTES = 48 * 1024 * 1024,
  KIRINO_RECORDING_PROBE_READS = 4096,
  KIRINO_RECORDING_PROBE_MILLISECONDS = 30000,
  KIRINO_RECORDING_COMPLETE_BYTES = 1024 * 1024
};

typedef struct {
  /* Optional fresh separate continuous observer. It must not be attached to
   * playback. Its source identity remains constant; tail probing starts a fresh
   * epoch. */
  KirinoAnalysis *observer;
  uint16_t service_id;
  /* Caller provides one finite recording and checks each response against its
   * known URL, length and available validators, reporting SOURCE_CHANGED on
   * mismatches. This does not require or assert a strong transport identity.
   * Bounded endpoint confidence describes measured media timestamps only. */
  bool source_consistency_checked;
  uint64_t max_bytes, max_reads;
  uint32_t max_milliseconds;
} KirinoRecordingProbeConfig;

/* Serialized caller-owned independent reader. No decoder or output is created.
 * Zero limits select the shared policy above; larger limits are clamped.
 * Partial evidence is returned on LIMIT/EOF/error. Unknown is never zero time.
 */
KirinoStatus kirino_recording_time_probe(const KirinoSource *, const KirinoRecordingProbeConfig *,
                                         KirinoRecordingTimeInfo *);
typedef struct KirinoClockSnapshot KirinoClockSnapshot;
typedef struct KirinoClockEvidence KirinoClockEvidence;
typedef struct KirinoProgramProjection KirinoProgramProjection;

typedef enum {
  KIRINO_PROJECTION_UNKNOWN,
  KIRINO_PROJECTION_KNOWN,
  KIRINO_PROJECTION_AMBIGUOUS,
  KIRINO_PROJECTION_STALE,
  KIRINO_PROJECTION_ABSENT
} KirinoProjectionState;

typedef enum {
  KIRINO_PROJECTION_NO_REASON,
  KIRINO_PROJECTION_NO_EVIDENCE,
  KIRINO_PROJECTION_NO_CLOCK,
  KIRINO_PROJECTION_NO_UTC,
  KIRINO_PROJECTION_OUTSIDE_COVERAGE,
  KIRINO_PROJECTION_CONFLICT,
  KIRINO_PROJECTION_FOREIGN_SCOPE,
  KIRINO_PROJECTION_EVICTED,
  KIRINO_PROJECTION_NO_PROGRAM,
  KIRINO_PROJECTION_INCOMPLETE_PROGRAM,
  KIRINO_PROJECTION_LIMIT
} KirinoProjectionReason;

/* Evidence is borrowed from a retained clock snapshot or owned media output.
 * Keep that owner alive through projection. Numeric times cannot create it. */
typedef struct {
  const KirinoClockEvidence *evidence;
  KirinoTime time;
  uint64_t native_epoch, presentation_epoch;
} KirinoClockStamp;

typedef struct {
  uint64_t ntp32_32;
  int64_t ticks;
  uint32_t timescale;
} KirinoMMTSourcePoint;

typedef struct {
  uint64_t begin, end;
} KirinoClockInputRange;

typedef enum {
  KIRINO_CLOCK_UTC_UNKNOWN,
  KIRINO_CLOCK_UTC_QUALIFIED,
  KIRINO_CLOCK_UTC_CONFLICTING
} KirinoClockUTCQualification;

typedef struct {
  KirinoTime begin, end;
  uint64_t first_pcr_offset, last_pcr_offset;
  uint16_t pcr_pid;
} KirinoTSClockIntervalView;

typedef struct {
  KirinoServiceTransportView service;
  uint64_t route_generation;
  KirinoMMTSourcePoint begin, end;
  uint64_t first_evidence_offset, last_evidence_offset;
} KirinoMMTClockIntervalView;

typedef struct {
  uint64_t id;
  KirinoObservationID observation;
  KirinoServiceID service;
  KirinoTransport kind;

  union {
    KirinoTSClockIntervalView ts;
    KirinoMMTClockIntervalView mmt;
  } value;
} KirinoClockIntervalView;

typedef struct {
  uint64_t before_pcr_offset, after_pcr_offset;
  KirinoTime utc, before_pcr, after_pcr;
  uint8_t table_id;
} KirinoTSClockAnchorView;

typedef struct {
  KirinoMMTSourcePoint source;
  KirinoMMTNetworkFlow flow;
  uint64_t ntp_observed_offset, calendar_observed_offset;
  bool has_era, has_calendar;
  int32_t era;
  uint8_t leap_indicator;
  int8_t precision_log2;
  KirinoClockUTCQualification qualification;
  KirinoTime lower_utc, upper_utc;
} KirinoMMTClockAnchorView;

typedef struct {
  uint64_t interval_id, observed_offset;
  KirinoTransport kind;

  union {
    KirinoTSClockAnchorView ts;
    KirinoMMTClockAnchorView mmt;
  } value;
} KirinoClockAnchorView;

typedef struct {
  uint16_t transport_stream_id, service_id, pid;
  uint64_t raw_pts, pts_offset;
} KirinoTSClockSourceView;

typedef struct {
  KirinoClockInputRange range;
  uint16_t source_packet_id;
  uint8_t table_version;
} KirinoMMTMappingReceiptView;

typedef struct {
  KirinoMMTMappingReceiptView timestamp, extended_timestamp;
} KirinoMMTMappingReceiptsView;

typedef struct {
  KirinoTrackTransportView track;
  KirinoMMTSourcePoint pts, dts;
  KirinoClockInputRange input_range, mpu_head;
  bool has_used_receipts;
  /* Borrowed from the point's owner, with the same lifetime as track bytes. */
  const KirinoMMTMappingReceiptsView *used_receipts, *supporting_receipts;
  uint8_t leap_indicator;
  int64_t applied_leap_correction;
  uint32_t mpu_sequence;
  uint64_t access_unit_index, configuration_revision;
  bool ordinal_qualified, initial_media_head;
} KirinoMMTClockSourceView;

typedef struct {
  KirinoClockStamp stamp;
  KirinoObservationID observation, media_observation;
  bool has_media_binding;
  uint64_t media_configuration_revision;
  KirinoServiceID service;
  KirinoTrackID track;
  uint64_t interval_id, physical_offset, acquisition_sequence;
  KirinoTime utc_lower, utc_upper;
  KirinoProjectionState state;
  KirinoProjectionReason reason;
  KirinoTransport kind;

  union {
    KirinoTSClockSourceView ts;
    KirinoMMTClockSourceView mmt;
  } value;
} KirinoClockPointView;

typedef struct {
  KirinoObservationID observation;
  uint64_t revision;
  KirinoAcquisitionItem acquisition;
  const KirinoClockIntervalView *intervals;
  size_t interval_count;
  const KirinoClockAnchorView *anchors;
  size_t anchor_count;
  const KirinoClockPointView *points;
  size_t point_count;
  bool origin_observed;
  KirinoRecordingOriginView recording_origin;
} KirinoClockSnapshotView;

typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  KirinoTrackID track;
  uint64_t native_epoch, presentation_epoch, interval_id;
  KirinoTime presented, valid_begin, valid_end, utc_lower, utc_upper;
  KirinoProjectionState state;
  KirinoProjectionReason reason;
  KirinoAcquisitionItem acquisition;
  KirinoSISourceView program_source;
  KirinoSISubjectView program_subject;
  const KirinoSIEventView *present, *following;
  uint64_t program_observed_offset;
  bool source_origin_proven;
  KirinoClockAnchorView lower_utc_witness, upper_utc_witness;
  KirinoTime utc_uncertainty;
} KirinoProgramProjectionView;

KirinoStatus kirino_analysis_clock_snapshot(KirinoAnalysis *, KirinoClockSnapshot **);
const KirinoClockSnapshotView *kirino_clock_snapshot_view(const KirinoClockSnapshot *);
void kirino_clock_snapshot_retain(KirinoClockSnapshot *);
void kirino_clock_snapshot_release(KirinoClockSnapshot *);
KirinoStatus kirino_program_project(const KirinoSISnapshot *, const KirinoClockSnapshot *,
                                    KirinoServiceID, KirinoClockStamp, KirinoProgramProjection **);
/* Compact immutable correlation publication. No point/anchor array is copied.
 * Evidence remains borrowed from its owned sample or full snapshot. */
typedef struct KirinoClockPublication KirinoClockPublication;
KirinoStatus kirino_analysis_clock_publication(KirinoAnalysis *, KirinoClockPublication **);
void kirino_clock_publication_retain(KirinoClockPublication *);
void kirino_clock_publication_release(KirinoClockPublication *);
const KirinoRecordingOriginView *
kirino_clock_publication_recording_origin(const KirinoClockPublication *);
KirinoStatus kirino_program_project_publication(const KirinoSISnapshot *,
                                                const KirinoClockPublication *, KirinoServiceID,
                                                KirinoClockStamp, KirinoProgramProjection **);
const KirinoProgramProjectionView *kirino_program_projection_view(const KirinoProgramProjection *);
void kirino_program_projection_retain(KirinoProgramProjection *);
void kirino_program_projection_release(KirinoProgramProjection *);
#ifdef __cplusplus
}
#endif
#endif
