/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_RESUME_H
#define KIRINO_RESUME_H
#include "kirino/catalog.h"
#include "kirino/input.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoResumeProof KirinoResumeProof;

typedef enum {
  KIRINO_RESUME_ACQUIRED,
  KIRINO_RESUME_NO_INDEX,
  KIRINO_RESUME_SOURCE,
  KIRINO_RESUME_ALIAS,
  KIRINO_RESUME_BOOTSTRAP,
  KIRINO_RESUME_CHANGED,
  KIRINO_RESUME_INITIALIZATION,
  KIRINO_RESUME_AUDIO_STATE,
  KIRINO_RESUME_SUBTITLE_STATE,
  KIRINO_RESUME_PROFILE,
  KIRINO_RESUME_LIMIT,
  KIRINO_RESUME_DEADLINE,
  KIRINO_RESUME_CANCELLED,
  KIRINO_RESUME_BUSY,
  KIRINO_RESUME_IO,
  KIRINO_RESUME_SCOPE
} KirinoResumeReason;

typedef enum {
  KIRINO_RESUME_DURATION_UNKNOWN,
  KIRINO_RESUME_DURATION_PROVISIONAL,
  KIRINO_RESUME_DURATION_COMPLETE
} KirinoResumeDurationState;

enum {
  KIRINO_RESUME_DURATION_MISSING_HEAD = 1u,
  KIRINO_RESUME_DURATION_MISSING_COMPONENT = 2u,
  KIRINO_RESUME_DURATION_MISSING_TERMINAL = 4u,
  KIRINO_RESUME_DURATION_MISSING_VIDEO_DURATION = 8u
};

typedef struct {
  KirinoTrackID track;
  KirinoTime target;
  uint64_t max_read_bytes, max_parse_bytes, max_reads, max_raw_bytes;
  size_t max_metadata_bytes, max_witnesses;
  uint32_t max_milliseconds;
} KirinoResumeRequest;

/* Zero limits select the bounded ceilings: 64 MiB physical reads, 96 MiB
 * parse/hash work, 256 reads, 32 MiB raw, 2 MiB metadata, 64 witnesses and 2 s.
 * A zero track chooses the current selected RAP. A valid target belongs to the
 * current native epoch. Historical proofs remain immutable after scope changes. */
typedef struct {
  KirinoResumeReason reason;
  uint64_t read_bytes, parse_bytes, reads, raw_begin, raw_end;
  size_t compared_witnesses, index_entries;
  bool index_coverage_complete;
} KirinoResumeReport;

typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  KirinoTrackID track;
  uint64_t native_epoch, configuration_revision;
  uint64_t raw_begin, raw_end, media_begin, media_end, parse_end;
  uint64_t bootstrap_begin, bootstrap_end;
  KirinoTime original_pts, replay_pts;
  uint64_t source_ntp;
  int64_t source_pts_offset, source_dts_offset;
  uint32_t source_timescale;
  size_t witness_count;
  KirinoResumeDurationState duration_state;
  /* PROVISIONAL is the exact observed source-time hull, not a complete
   * recording duration. A complete LATM AU supplies its own duration. */
  KirinoTime duration;
  KirinoTime access_unit_duration;
  uint32_t duration_missing_evidence;
  bool head_coverage, tail_coverage, selected_component_coverage;
} KirinoResumeProofView;

const KirinoResumeProofView *kirino_resume_proof_view(const KirinoResumeProof *);
/* Copy at most capacity bytes at a relative offset. No I/O or allocation. */
KirinoStatus kirino_resume_proof_copy(const KirinoResumeProof *, uint64_t offset, uint8_t *,
                                      size_t capacity, size_t *copied);
void kirino_resume_proof_retain(KirinoResumeProof *);
void kirino_resume_proof_release(KirinoResumeProof *);
#ifdef __cplusplus
}
#endif
#endif
