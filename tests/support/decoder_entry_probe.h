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
#ifdef __cplusplus
}
#endif
