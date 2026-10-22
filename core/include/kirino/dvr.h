/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DVR_H
#define KIRINO_DVR_H
#include "kirino/input.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoDVR KirinoDVR;
typedef struct KirinoDVRBytes KirinoDVRBytes;
typedef struct KirinoDVRSnapshot KirinoDVRSnapshot;

typedef enum {
  KIRINO_DVR_AVAILABLE,
  KIRINO_DVR_PENDING,
  KIRINO_DVR_DISABLED,
  KIRINO_DVR_NOT_SEEKABLE,
  KIRINO_DVR_INSUFFICIENT_BOOTSTRAP,
  KIRINO_DVR_POSITION_EVICTED,
  KIRINO_DVR_READER_OVERRUN,
  KIRINO_DVR_STALE_IDENTITY,
  KIRINO_DVR_TIMELINE_BOUNDARY,
  KIRINO_DVR_UNSUPPORTED_INPUT,
  KIRINO_DVR_LIMIT,
  KIRINO_DVR_FUTURE_LIMIT,
  KIRINO_DVR_POSITION_UNAVAILABLE,
  KIRINO_DVR_CANCELLED,
  KIRINO_DVR_INPUT_ENDED,
  KIRINO_DVR_INPUT_FAILED
} KirinoDVRReason;

typedef struct {
  uint64_t max_total_bytes, max_past_bytes, max_future_bytes;
  uint64_t max_index_bytes, max_index_entries, max_bootstrap_bytes;
  uint64_t max_readers, max_reader_bytes, max_jobs, max_export_pin_bytes;
  uint64_t max_writer_queue_bytes, max_snapshot_bytes;
} KirinoDVRLimits;

typedef struct {
  uint64_t dvr_id;
  KirinoSourceID source;
  uint64_t timeline_epoch;
  KirinoServiceID service;
  int64_t pts90k;
  uint64_t index_revision;
} KirinoDVRPosition;

typedef struct {
  KirinoDVRPosition begin, end;
} KirinoDVRRange;

typedef struct {
  uint64_t dvr_id;
  KirinoSourceID source;
  uint64_t index_revision, retained_begin, retained_end;
  const KirinoDVRRange *ranges;
  size_t range_count;
  KirinoDVRReason reason;
  bool finished;
  uint64_t used_bytes, reserved_bytes, peak_bytes;
} KirinoDVRSnapshotView;

KirinoStatus kirino_dvr_snapshot(KirinoDVR *, KirinoDVRSnapshot **);
const KirinoDVRSnapshotView *kirino_dvr_snapshot_view(const KirinoDVRSnapshot *);
void kirino_dvr_snapshot_retain(KirinoDVRSnapshot *);
void kirino_dvr_snapshot_release(KirinoDVRSnapshot *);
KirinoStatus kirino_dvr_position(const KirinoDVRSnapshot *, size_t range_index, KirinoTime,
                                 KirinoDVRPosition *);

/* Limits count retained page capacity, not a duration or a process RSS limit.
 * A zero past limit disables history regardless of the future limit. */
KirinoStatus kirino_dvr_create(KirinoSourceIdentity *, const KirinoDVRLimits *, KirinoDVR **);
KirinoStatus kirino_dvr_feed(KirinoDVR *, const uint8_t *, size_t, uint64_t source_offset);
KirinoStatus kirino_dvr_finish(KirinoDVR *, KirinoDVRReason);
void kirino_dvr_cancel(KirinoDVR *);
void kirino_dvr_retain(KirinoDVR *);
void kirino_dvr_release(KirinoDVR *);
KirinoStatus kirino_dvr_reserve_bytes(KirinoDVR *, size_t, KirinoDVRBytes **);
void kirino_dvr_bytes_retain(KirinoDVRBytes *);
void kirino_dvr_bytes_release(KirinoDVRBytes *);
#ifdef __cplusplus
}
#endif
#endif
