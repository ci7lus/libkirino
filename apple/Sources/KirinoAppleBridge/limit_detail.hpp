// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "KirinoFailureDetail.h"
#include <cstdint>
#include <optional>

namespace kirino::apple {
using LimitValue = std::optional<uint64_t>;

// Only the first refusal is kept: callers above it return the same LIMIT and
// would otherwise replace the site's values with their own coarser view.
inline KirinoStatus exceed(KirinoAppleLimitDetail &detail, KirinoAppleBudget budget,
                           KirinoMediaKind kind, LimitValue limit = {}, LimitValue used = {},
                           LimitValue requested = {}, uint32_t reason = 0) {
  if (detail.budget == KIRINO_APPLE_BUDGET_NONE)
    detail = {budget,
              kind,
              reason,
              limit.value_or(0),
              used.value_or(0),
              requested.value_or(0),
              limit.has_value(),
              used.has_value(),
              requested.has_value()};
  return KIRINO_LIMIT;
}

inline void adopt(KirinoAppleLimitDetail &detail, const KirinoAppleLimitDetail &inner) {
  if (detail.budget == KIRINO_APPLE_BUDGET_NONE)
    detail = inner;
}
} // namespace kirino::apple
