/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_COMMERCIAL_H
#define KIRINO_COMMERCIAL_H
#include "decode.h"
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Records silences heard in decoded audio. Thread-safe: a worker may feed a
 * detector while another thread reads it. Times are media microseconds. */
typedef struct KirinoCommercialDetector KirinoCommercialDetector;
KirinoStatus kirino_commercial_detector_create(KirinoCommercialDetector **);
void kirino_commercial_detector_release(KirinoCommercialDetector *);
/* Change of source, service, audio track, or timeline. Clears everything. */
void kirino_commercial_detector_reset(KirinoCommercialDetector *);
/* A seek. Keeps entries. Later entries are not linked to earlier ones. */
void kirino_commercial_detector_begin_range(KirinoCommercialDetector *);
/* Audio frames only; a frame without a valid pts or a known sample format is
 * ignored. The frame is read during the call and not retained. */
void kirino_commercial_detector_feed_audio(KirinoCommercialDetector *, const KirinoFrameView *);
/* Newest first, at most 45 s before position_us. Returns the count written. */
size_t kirino_commercial_detector_anchors(const KirinoCommercialDetector *, int64_t position_us,
                                          int64_t *out, size_t capacity);

typedef struct {
  uint64_t generation, native_epoch, audio_revision;
} KirinoCommercialScope;

typedef struct {
  int64_t start_us, decision_us;
  KirinoCommercialScope scope;
} KirinoCommercialBreak;

/* Configure before launching a worker. A new generation rejects older workers
 * and starts a new range while retaining the first observed audio origin. */
void kirino_commercial_detector_configure_notifications(KirinoCommercialDetector *, bool enabled,
                                                        uint64_t generation);
/* Raise the admission floor before an audio selection or timeline change. */
void kirino_commercial_detector_require_scope(KirinoCommercialDetector *, KirinoCommercialScope);
void kirino_commercial_detector_feed_audio_scoped(KirinoCommercialDetector *,
                                                  const KirinoFrameView *, KirinoCommercialScope);
/* Removes matching results up to the playback position, oldest first. */
size_t kirino_commercial_detector_take_breaks(KirinoCommercialDetector *, int64_t position_us,
                                              KirinoCommercialScope, KirinoCommercialBreak *,
                                              size_t capacity);

typedef struct {
  void *context;
  /* Blocking. Fills out and sets *received. A different total length returns
   * KIRINO_SOURCE_CHANGED. Cancellation returns KIRINO_CANCELLED. */
  KirinoStatus (*read)(void *context, uint64_t offset, size_t count, uint8_t *out,
                       size_t *received);
} KirinoCommercialReader;

typedef enum {
  KIRINO_COMMERCIAL_SEARCH_ECONOMICAL,
  KIRINO_COMMERCIAL_SEARCH_THOROUGH
} KirinoCommercialSearchEffort;

typedef enum {
  KIRINO_WALK_GRID_ENDED,
  KIRINO_WALK_BUDGET_EXHAUSTED,
  KIRINO_WALK_SOURCE_ENDED,
  KIRINO_WALK_READ_FAILED,
  KIRINO_WALK_SOURCE_CHANGED,
  KIRINO_WALK_CANCELLED
} KirinoCommercialWalkReason;

typedef struct {
  const int64_t *anchors_us;
  size_t anchor_count;
  /* Only the first anchors start a walk; the rest can still support an end
   * found from them. Zero walks every anchor. */
  size_t walked_anchor_count;
  int64_t position_us;
  uint64_t position_byte;
  double bytes_per_second;
  uint64_t source_length;
  uint16_t ts_service_id; /* Resolved, because a new demux has a new identity. */
  uint16_t audio_pid;     /* The selected audio track. */
  KirinoCommercialSearchEffort search_effort;
  uint32_t probe_window_ms; /* 1500...4000 */
} KirinoCommercialWalkRequest;

typedef struct {
  bool has_end;
  int64_t end_us;
  bool has_end_byte;
  uint64_t end_byte;
  KirinoCommercialWalkReason reason;
  uint32_t reads;
  uint64_t bytes;
} KirinoCommercialWalkResult;

/* Finds where a commercial break ends with few bounded reads of TS audio.
 * Blocks in reader->read. KIRINO_UNSUPPORTED for a probe window outside
 * 1500...4000 ms or an unknown search effort. */
KirinoStatus kirino_commercial_walk(const KirinoCommercialWalkRequest *,
                                    const KirinoCommercialReader *, KirinoCommercialWalkResult *);
#ifdef __cplusplus
}
#endif
#endif
