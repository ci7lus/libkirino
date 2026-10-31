// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/resume.hpp"

namespace kirino::mmt {
struct DurationEvidence {
  KirinoResumeDurationState state = KIRINO_RESUME_DURATION_UNKNOWN;
  KirinoTime observed_hull{};
};

DurationEvidence observed_duration(std::span<const Witness>,
                                   std::span<const KirinoTime> terminal_durations) noexcept;
} // namespace kirino::mmt
