// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <kirino/analysis.h>
#include <memory>
#include <optional>
#include <span>

namespace kirino {
// Single-reader adapter. Physical intervals, not bytes charged to an I/O
// operation, define acquisition boundaries.
class TSObserver {
public:
  explicit TSObserver(KirinoAnalysis *, bool playback = false, bool shared_budget = false);

  KirinoAnalysis *programs() const noexcept { return critical.get(); }

  ~TSObserver();
  TSObserver(const TSObserver &) = delete;
  TSObserver &operator=(const TSObserver &) = delete;
  KirinoStatus observe(std::span<const uint8_t>, uint64_t physical_offset);
  KirinoStatus seek(uint64_t actual_offset);

private:
  KirinoAnalysis *analysis;
  std::unique_ptr<KirinoAnalysis> critical;
  std::optional<uint64_t> expected;
};
} // namespace kirino
