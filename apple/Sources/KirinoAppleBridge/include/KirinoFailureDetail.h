/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_FAILURE_DETAIL_H
#define KIRINO_FAILURE_DETAIL_H
#include "kirino/types.h"

typedef enum {
  KIRINO_APPLE_FAILURE_UNKNOWN,
  KIRINO_APPLE_FAILURE_WORKER_OPEN,
  KIRINO_APPLE_FAILURE_WORKER_STEP,
  KIRINO_APPLE_FAILURE_FRAME_CONVERSION
} KirinoAppleFailureOperation;

typedef enum {
  KIRINO_APPLE_PLATFORM_NONE,
  KIRINO_APPLE_PLATFORM_CORE_VIDEO,
  KIRINO_APPLE_PLATFORM_OS_STATUS
} KirinoApplePlatformErrorDomain;

/* The resource whose bound produced a step's KIRINO_LIMIT. Values are bytes,
 * except PACKET_COUNT, QUEUED_RUNS and COUNTER (counts) and CODEC_RECOVERY,
 * whose unit follows its reason. */
typedef enum {
  KIRINO_APPLE_BUDGET_NONE,
  KIRINO_APPLE_BUDGET_PACKET_BYTES,    /* compressed bytes queued for one kind */
  KIRINO_APPLE_BUDGET_PACKET_COUNT,    /* compressed packets queued for one kind */
  KIRINO_APPLE_BUDGET_QUEUED_RUNS,     /* runs waiting behind the active one */
  KIRINO_APPLE_BUDGET_REPLAY_PACKET,   /* one packet larger than the replay bound */
  KIRINO_APPLE_BUDGET_RECOVERY_TARGET, /* video over budget with no run to recover */
  KIRINO_APPLE_BUDGET_FRAME_BYTES,     /* decoded, converted or scaled frame size */
  KIRINO_APPLE_BUDGET_IMAGE_BOUND,     /* image bound of the video budget or scaler */
  KIRINO_APPLE_BUDGET_DEINTERLACE,     /* deinterlacer pending bound */
  KIRINO_APPLE_BUDGET_CODEC_RECOVERY, /* recovery after INVALID_DATA; KirinoAppleCodecRecoveryLimit */
  KIRINO_APPLE_BUDGET_INPUT,          /* input read bound; KirinoAppleInputLimit */
  KIRINO_APPLE_BUDGET_DEMUX,          /* core demux; its cause is not exposed */
  KIRINO_APPLE_BUDGET_DECODER,        /* core decoder; KirinoDecodeReason */
  KIRINO_APPLE_BUDGET_COUNTER         /* serial or offset overflow; KirinoAppleCounter */
} KirinoAppleBudget;

typedef enum {
  KIRINO_APPLE_INPUT_LIMIT_UNKNOWN,
  KIRINO_APPLE_INPUT_LIMIT_BYTES,
  KIRINO_APPLE_INPUT_LIMIT_READS,
  KIRINO_APPLE_INPUT_LIMIT_DEADLINE
} KirinoAppleInputLimit;

typedef enum {
  KIRINO_APPLE_CODEC_RECOVERY_UNKNOWN,
  KIRINO_APPLE_CODEC_RECOVERY_CALLS,       /* codec calls without progress */
  KIRINO_APPLE_CODEC_RECOVERY_BYTES,       /* packet bytes sent while recovering */
  KIRINO_APPLE_CODEC_RECOVERY_MILLISECONDS /* codec time while recovering */
} KirinoAppleCodecRecoveryLimit;

typedef enum {
  KIRINO_APPLE_COUNTER_UNKNOWN,
  KIRINO_APPLE_COUNTER_VIDEO_SAMPLE_SERIAL,
  KIRINO_APPLE_COUNTER_VIDEO_FRAME_SERIAL,
  KIRINO_APPLE_COUNTER_INPUT_BYTES
} KirinoAppleCounter;

typedef struct {
  KirinoAppleBudget budget;
  KirinoMediaKind kind;
  uint32_t reason; /* Enum named by the budget; zero otherwise. */
  uint64_t limit, used, requested;
  bool limit_valid, used_valid, requested_valid;
} KirinoAppleLimitDetail;

typedef struct {
  KirinoAppleFailureOperation operation;
  KirinoStatus primary_status, metadata_status;
  KirinoApplePlatformErrorDomain platform_domain;
  int32_t platform_code;
  bool metadata_valid, platform_valid;
  KirinoAppleLimitDetail limit; /* Set by step when its result is KIRINO_LIMIT. */
} KirinoAppleFailureDetail;

static inline KirinoStatus kirino_apple_record_step_failure(KirinoStatus primary,
                                                            KirinoStatus metadata,
                                                            KirinoAppleFailureDetail *detail) {
  if (detail->operation == KIRINO_APPLE_FAILURE_UNKNOWN)
    detail->operation = KIRINO_APPLE_FAILURE_WORKER_STEP;
  detail->primary_status = primary;
  detail->metadata_status = metadata;
  detail->metadata_valid = true;
  bool primary_failed = primary != KIRINO_OK && primary != KIRINO_AGAIN && primary != KIRINO_END;
  return primary_failed || metadata == KIRINO_OK ? primary : metadata;
}
#endif
