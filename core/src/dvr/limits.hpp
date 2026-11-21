// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include <cstddef>

namespace kirino::dvr {
inline constexpr size_t index_point_overhead = 64;
KirinoDVRLimits resolve_limits(KirinoDVRLimits);
} // namespace kirino::dvr
