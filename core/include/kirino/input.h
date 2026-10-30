/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_INPUT_H
#define KIRINO_INPUT_H
#include "kirino/source.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoSourceIdentity KirinoSourceIdentity;
typedef struct KirinoInput KirinoInput;

typedef enum {
  KIRINO_OUTER_UNKNOWN,
  KIRINO_OUTER_TS188,
  KIRINO_OUTER_TS192,
  KIRINO_OUTER_TS204,
  KIRINO_OUTER_TLV
} KirinoInputOuter;

typedef enum { KIRINO_INNER_UNKNOWN, KIRINO_INNER_TS, KIRINO_INNER_MMT } KirinoInputInner;

typedef enum {
  KIRINO_INPUT_UNOBSERVED,
  KIRINO_INPUT_INSUFFICIENT,
  KIRINO_INPUT_IDENTIFIED,
  KIRINO_INPUT_UNRECOGNIZED
} KirinoInputState;

typedef enum {
  /* NONE also preserves an upstream LIMIT whose finer cause is unavailable. */
  KIRINO_INPUT_END_NONE,
  KIRINO_INPUT_END_EOF,
  KIRINO_INPUT_END_BYTE_LIMIT,
  KIRINO_INPUT_END_READ_LIMIT,
  KIRINO_INPUT_END_DEADLINE,
  KIRINO_INPUT_END_CANCELLED,
  KIRINO_INPUT_END_IO_ERROR
} KirinoInputEnd;

enum {
  KIRINO_CANDIDATE_TS188 = 1,
  KIRINO_CANDIDATE_TS192 = 2,
  KIRINO_CANDIDATE_TS204 = 4,
  KIRINO_CANDIDATE_TLV = 8
};

enum {
  KIRINO_INNER_REASON_CONTEXT_MISSING = 1,
  KIRINO_INNER_REASON_PROFILE = 2,
  KIRINO_INNER_REASON_INVALID = 4,
  KIRINO_INNER_REASON_INSUFFICIENT = 8
};

enum {
  KIRINO_IDENTIFY_TS_WRAPPERS = 1,
  KIRINO_IDENTIFY_TLV = 2,
  KIRINO_IDENTIFY_MMTP_V0_UDP = 4,
  KIRINO_IDENTIFY_MMTP_V0_HCFB = 8
};

typedef struct {
  KirinoSourceIdentity *identity;
  KirinoInputOuter hint_outer;
  KirinoInputInner hint_inner;
  uint64_t max_probe_bytes, max_probe_reads;
  uint32_t max_probe_milliseconds;
  size_t max_retained_bytes;
  bool wait_for_mmt_context; /* Continue HCFB identification within probe limits. */
} KirinoInputConfig;

typedef struct {
  KirinoSourceID source;
  KirinoInputOuter outer;
  KirinoInputInner inner;
  KirinoInputState state;
  KirinoInputEnd end_reason;
  uint32_t candidate_mask, inner_reason, identification_profiles;
  uint32_t observed_profiles; /* Proven prefix profiles; identification_profiles lists support. */
  uint64_t observed_begin, observed_end, observed_bytes, read_count;
  size_t retained_bytes, leading_bytes,
      packet_count; /* Prefix payload; excludes reader/caller storage. */
  bool hint_mismatch;
} KirinoInputInfo;

KirinoStatus kirino_source_identity_create(KirinoSourceIdentity **);
KirinoSourceID kirino_source_identity_id(const KirinoSourceIdentity *);
void kirino_source_identity_retain(KirinoSourceIdentity *);
void kirino_source_identity_release(KirinoSourceIdentity *);
/* create retains callbacks and identity. Zero limits select bounded defaults.
 * probe/info/read/seek are serialized on one worker; only cancel is concurrent.
 * A failed probe keeps its classification/terminal evidence available to info.
 * Identified bytes are replayed unchanged, including any leading damage. */
KirinoStatus kirino_input_create(const KirinoSource *, const KirinoInputConfig *, KirinoInput **);
KirinoStatus kirino_input_probe(KirinoInput *);
void kirino_input_info(const KirinoInput *, KirinoInputInfo *);
/* Borrowed callback view. Retain it to outlive the input handle's owner. */
KirinoSource kirino_input_source(KirinoInput *);
void kirino_input_retain(KirinoInput *);
void kirino_input_release(KirinoInput *);
void kirino_input_cancel(KirinoInput *);
#ifdef __cplusplus
}
#endif
#endif
