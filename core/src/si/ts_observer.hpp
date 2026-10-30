// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <kirino/analysis.h>
#include <memory>
#include <optional>
#include <span>

namespace kirino {
namespace analysis {
struct TSState;
}

// Single-reader adapter. Physical intervals, not bytes charged to an I/O
// operation, define acquisition boundaries.
class TSObserver {
public:
  explicit TSObserver(KirinoAnalysis *, bool playback = false, bool shared_budget = false,
                      std::optional<KirinoServiceSelector> playback_selection = std::nullopt);

  analysis::TSState *programs() const noexcept { return critical.get(); }

  ~TSObserver();
  TSObserver(const TSObserver &) = delete;
  TSObserver &operator=(const TSObserver &) = delete;
  KirinoStatus observe(std::span<const uint8_t>, uint64_t physical_offset);
  KirinoStatus seek(uint64_t actual_offset);

private:
  KirinoAnalysis *analysis;
  std::unique_ptr<analysis::TSState> critical;
  std::optional<uint64_t> expected;
};
} // namespace kirino
