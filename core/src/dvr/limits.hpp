// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include <cstddef>

namespace kirino::dvr {
inline constexpr size_t index_point_overhead = 64;
KirinoDVRLimits resolve_limits(KirinoDVRLimits);

struct DVRLayout {
  KirinoDVRLimits limits;
  size_t history_capacity, slots, framing_bytes, range_count;
  size_t ingress_storage_bytes, job_bytes, result_bytes, live_bytes, recommended_bytes;
};

DVRLayout budget_layout(KirinoDVRLimits);
void validate_limits(KirinoDVRLimits);
size_t write_job_bytes();
size_t write_buffer_bytes(size_t chunk, uint64_t span, size_t ts_receipts, size_t tlv_receipts);
size_t write_result_bytes(size_t path_bytes, size_t ranges);
size_t recording_storage_bytes(size_t queue, size_t ranges);
} // namespace kirino::dvr
