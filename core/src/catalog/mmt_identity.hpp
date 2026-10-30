// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/context.hpp"
#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kirino::catalog {
struct MMTServiceKey {
  mmt::ContextKey context;
  std::vector<uint8_t> package;
  auto operator<=>(const MMTServiceKey &) const = default;
};

struct MMTTrackKey {
  MMTServiceKey service;
  std::vector<uint8_t> asset;
  auto operator<=>(const MMTTrackKey &) const = default;
};

struct MMTMptProof {
  std::span<const MMTTrackKey> tracks;
  uint64_t offset = 0;
};

struct MMTDesiredService {
  MMTServiceKey service;
  std::optional<MMTMptProof> current_mpt;
};
} // namespace kirino::catalog
