/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
  uint64_t opens, sends, receives;
} DecoderEntryCounts;

DecoderEntryCounts kirino_test_decoder_entries(void);

typedef struct {
  uint64_t arms, hits, pending;
} VideoAllocationFaultCounts;

void kirino_test_fail_next_video_allocation(void);
VideoAllocationFaultCounts kirino_test_video_allocation_faults(void);
#ifdef __cplusplus
}
#endif
