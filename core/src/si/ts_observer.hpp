// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <kirino/analysis.h>
#include <optional>
#include <span>

namespace kirino {
// Single-reader adapter. Physical intervals, not bytes charged to an I/O
// operation, define acquisition boundaries.
class TSObserver {
public:
  explicit TSObserver(KirinoAnalysis *);
  ~TSObserver();
  TSObserver(const TSObserver &) = delete;
  TSObserver &operator=(const TSObserver &) = delete;
  KirinoStatus observe(std::span<const uint8_t>, uint64_t physical_offset);
  KirinoStatus seek(uint64_t actual_offset);

private:
  KirinoAnalysis *analysis;
  std::optional<uint64_t> expected;
};
} // namespace kirino
