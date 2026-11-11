// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kirino::commercial {
inline constexpr size_t kMaxSceneWindowBytes = 8 * 1024 * 1024;

struct SceneSample {
  int64_t time_us;
  double mean_difference;
  unsigned segment;
  bool has_detail;
};

using SceneWindow = std::vector<SceneSample>;
enum class SceneEvidence { unknown, continuous, needs_lead_in };

SceneWindow decode_scene_window(std::span<const uint8_t> bytes, uint16_t service_id,
                                int64_t expected_us);
SceneEvidence scene_evidence(const SceneWindow &window, int64_t center_us, int64_t duration_us);
} // namespace kirino::commercial
