/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_TIMING_H
#define KIRINO_TIMING_H
#include "analysis.h"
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
  uint64_t observed_begin, observed_end_offset, read_bytes, read_count;
  uint32_t elapsed_milliseconds;
  KirinoStatus probe_status;
} KirinoRecordingTimeInfo;

typedef struct {
  /* Optional fresh separate continuous observer. It must not be attached to
   * playback. Its source identity remains constant; tail probing starts a fresh
   * epoch. */
  KirinoAnalysis *observer;
  uint16_t service_id;
  /* Caller confirms that this separately opened reader matches its recording
   * witness and reports SOURCE_CHANGED if that validation is lost. */
  bool identity_verified;
  uint64_t max_bytes, max_reads;
  uint32_t max_milliseconds;
} KirinoRecordingProbeConfig;

/* Serialized caller-owned independent reader. No decoder or output is created.
 * Zero limits select 1 MiB /128 reads /1000 ms; larger limits are clamped.
 * Partial evidence is returned on LIMIT/EOF/error. Unknown is never zero time.
 */
KirinoStatus kirino_recording_time_probe(const KirinoSource *, const KirinoRecordingProbeConfig *,
                                         KirinoRecordingTimeInfo *);
#ifdef __cplusplus
}
#endif
#endif
