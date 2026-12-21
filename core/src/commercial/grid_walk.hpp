// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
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
enum class ProbeCheck { silence, scene, end_marker, fresh_end_marker, extension, fade };

struct ProbePoint {
  int64_t time_us;
  ProbeCheck check = ProbeCheck::silence;
  // An empty answer must cover everything it rules out: the grid tolerance
  // around a silence, or the whole interval that accepts an end marker.
  bool complete = false;
};

struct ProbeSilence {
  int64_t center_us;
  int64_t duration_us;
  bool continuous_scene = false;
  bool reliable_audio = true;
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

enum class ShortSpot { none, pair, sequence };

struct WalkResult {
  std::optional<int64_t> end_us;
  WalkReason reason = WalkReason::grid_ended;
  uint32_t reads = 0; // Filled by the caller of the walk, which knows the bytes.
  uint64_t bytes = 0;
  ShortSpot short_spot = ShortSpot::none;
};

using Probe = std::function<ProbeOutcome(ProbePoint)>;
enum class SearchEffort { economical, thorough };

struct WalkOptions {
  SearchEffort effort = SearchEffort::economical;
  // Later anchors start no walk, but can still support an end found from these.
  size_t max_walked_anchors = SIZE_MAX;
};

// Walks 15 and 30 s grid points from the anchors, newest first.
WalkResult walk_grid(std::span<const int64_t> anchors_us, int64_t position_us, const Probe &probe,
                     const WalkOptions &options);
// Optional, after the normal walk and its end-marker checks have finished.
WalkResult follow_short_spot(int64_t end_us, const Probe &probe,
                             ShortSpot check = ShortSpot::sequence);
} // namespace kirino::commercial
