// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace kirino::commercial {
inline constexpr int64_t kGridHitUs = 600'000;
inline constexpr int64_t kTightGridHitUs = 300'000;
inline constexpr int64_t kShortSilenceUs = 400'000;
inline constexpr int64_t kSceneSilenceLimitUs = 700'000;
enum class ProbeCheck { silence, scene, end_marker, fresh_end_marker };

struct ProbePoint {
  int64_t time_us;
  ProbeCheck check = ProbeCheck::silence;
};

struct ProbeSilence {
  int64_t center_us;
  int64_t duration_us;
  bool continuous_scene = false;
};

struct ProbeOutcome {
  enum class Kind {
    located,
    unlocated,
    ended, // The target lies past the known source length.
    budget_exhausted,
    failed,
    source_changed,
    cancelled
  } kind = Kind::unlocated;
  std::vector<ProbeSilence> silences;
  std::optional<int64_t> confirmed_end_us = std::nullopt;
};
enum class WalkReason {
  grid_ended,
  budget_exhausted,
  source_ended,
  read_failed,
  source_changed,
  cancelled
};

struct WalkResult {
  std::optional<int64_t> end_us;
  WalkReason reason = WalkReason::grid_ended;
  uint32_t reads = 0; // Filled by the caller of the walk, which knows the bytes.
  uint64_t bytes = 0;
};

using Probe = std::function<ProbeOutcome(ProbePoint)>;
enum class SearchEffort { economical, thorough };

struct WalkOptions {
  SearchEffort effort = SearchEffort::economical;
};

// Walks 15 and 30 s grid points from the anchors, newest first.
WalkResult walk_grid(std::span<const int64_t> anchors_us, int64_t position_us, const Probe &probe,
                     const WalkOptions &options);
} // namespace kirino::commercial
