/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_RECORDING_H
#define KIRINO_RECORDING_H
#include "analysis.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoRecordingOrigin KirinoRecordingOrigin;

typedef enum {
  KIRINO_RECORDING_ORIGIN_UNOBSERVED,
  KIRINO_RECORDING_ORIGIN_PENDING,
  KIRINO_RECORDING_ORIGIN_ESTIMATED,
  KIRINO_RECORDING_ORIGIN_UNAVAILABLE
} KirinoRecordingOriginState;

typedef enum {
  KIRINO_RECORDING_PRECISION_UNKNOWN,
  KIRINO_RECORDING_PRECISION_BOUNDED,
  KIRINO_RECORDING_PRECISION_DEGRADED
} KirinoRecordingOriginPrecision;

typedef enum {
  KIRINO_RECORDING_RELIABILITY_NONE,
  KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED,
  KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED,
  KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED
} KirinoRecordingOriginReliability;

typedef enum {
  KIRINO_RECORDING_REASON_NONE,
  KIRINO_RECORDING_REASON_NO_UTC_ANCHOR,
  KIRINO_RECORDING_REASON_ORIGIN_PENDING,
  KIRINO_RECORDING_REASON_MAPPING_PENDING,
  KIRINO_RECORDING_REASON_HEAD_MISSING,
  KIRINO_RECORDING_REASON_CONTINUITY_LOST,
  KIRINO_RECORDING_REASON_EVIDENCE_EVICTED,
  KIRINO_RECORDING_REASON_CONFLICT,
  KIRINO_RECORDING_REASON_LIMIT,
  KIRINO_RECORDING_REASON_SOURCE_CHANGED
} KirinoRecordingOriginReason;

typedef struct {
  KirinoSourceID source;
  KirinoServiceID service;
  KirinoServiceTransportView transport;
  uint64_t revision, origin_identity, continuity_identity;
  bool head_coverage;
  KirinoTime media_origin;
  /* UTC uses Unix seconds, epoch zero. Both bounds are valid or neither is.
     The upper bound is exclusive. estimated_utc survives lost continuity. */
  KirinoTime estimated_utc, lower_utc, upper_utc, anchor_resolution;
  uint64_t first_anchor_offset;
  bool has_anchor;
  KirinoRecordingOriginState state;
  KirinoRecordingOriginPrecision precision;
  /* reliability is the trust in estimated_utc itself; precision says whether its range is confirmed. */
  KirinoRecordingOriginReliability reliability;
  KirinoRecordingOriginReason reason;
} KirinoRecordingOriginView;

/* Single analysis worker only. No I/O or media decoding. The fixed query
   allocates nothing; publication handles charge the shared snapshot budget. */
KirinoStatus kirino_analysis_recording_origin(KirinoAnalysis *, KirinoRecordingOrigin **);
/* For MMT, the transport bytes in a query copy are valid only until the next feed, demux step or seed
   on that analysis; use kirino_analysis_recording_origin to retain them. */
KirinoStatus kirino_analysis_query_recording_origin(const KirinoAnalysis *,
                                                    KirinoRecordingOriginView *);
/* Before the first nonempty feed, same source and selected service only. */
KirinoStatus kirino_analysis_seed_recording_origin(KirinoAnalysis *, const KirinoRecordingOrigin *);
const KirinoRecordingOriginView *kirino_recording_origin_view(const KirinoRecordingOrigin *);
void kirino_recording_origin_retain(KirinoRecordingOrigin *);
void kirino_recording_origin_release(KirinoRecordingOrigin *);
#ifdef __cplusplus
}
#endif
#endif
