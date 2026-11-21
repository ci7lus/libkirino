// SPDX-License-Identifier: MPL-2.0
#include "limits.hpp"
#include "tlv_index.hpp"
#include "transport_index.hpp"
#include <algorithm>

namespace kirino::dvr {
KirinoDVRLimits resolve_limits(KirinoDVRLimits limits) {
  if (limits.max_index_entries == KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES) {
    constexpr auto charge =
        std::min(sizeof(AccessPoint), sizeof(TLVIndex::Point)) + index_point_overhead;
    limits.max_index_entries = std::max(uint64_t{1}, limits.max_index_bytes / charge);
  }
  return limits;
}
} // namespace kirino::dvr
