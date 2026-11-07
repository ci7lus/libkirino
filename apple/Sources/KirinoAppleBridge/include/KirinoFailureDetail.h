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

typedef struct {
  KirinoAppleFailureOperation operation;
  KirinoStatus primary_status, metadata_status;
  KirinoApplePlatformErrorDomain platform_domain;
  int32_t platform_code;
  bool metadata_valid, platform_valid;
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
