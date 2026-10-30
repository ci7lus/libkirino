// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <compare>
#include <cstdint>
#include <vector>

namespace kirino::catalog {
struct MMTServiceKey {
  uint32_t context;
  std::vector<uint8_t> package;
  auto operator<=>(const MMTServiceKey &) const = default;
};

struct MMTTrackKey {
  MMTServiceKey service;
  std::vector<uint8_t> asset;
  auto operator<=>(const MMTTrackKey &) const = default;
};
enum class MMTTrackAcquisition { preserve, await_mpt };

struct MMTPackageObservation {
  MMTServiceKey service;
  MMTTrackAcquisition tracks = MMTTrackAcquisition::await_mpt;
};
} // namespace kirino::catalog
