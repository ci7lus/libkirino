// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "input/input_internal.hpp"
#include <kirino/analysis.h>
#include <memory>

namespace kirino {
class TSObserver;

class SourceIO {
public:
  explicit SourceIO(const KirinoSource &);
  ~SourceIO();
  void begin(uint64_t, uint32_t);
  void end();
  void suspend_deadline(bool);
  void cancel() noexcept;
  void seek_completed() noexcept;
  int read(uint8_t *, int) noexcept;
  int64_t seek(int64_t, int) noexcept;
  bool interrupted() const noexcept;
  KirinoStatus status() const noexcept;
  KirinoSourceInfo info() const noexcept;
  void set_status(KirinoStatus) noexcept;
  void attach(const KirinoSource &, KirinoAnalysis *);
  KirinoAnalysis *programs() const noexcept;

  KirinoSource original_source() const noexcept { return original; }

private:
  KirinoSource original;
  std::unique_ptr<InputReader> reader;
  std::unique_ptr<TSObserver> observer;
  uint64_t cursor = 0;
};
} // namespace kirino
