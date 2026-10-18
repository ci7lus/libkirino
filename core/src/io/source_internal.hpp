// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "input/input_internal.hpp"

namespace kirino {
class SourceIO {
public:
  explicit SourceIO(const KirinoSource &);
  ~SourceIO();
  void begin(uint64_t, uint32_t);
  void end();
  void cancel() noexcept;
  void seek_completed() noexcept;
  int read(uint8_t *, int) noexcept;
  int64_t seek(int64_t, int) noexcept;
  bool interrupted() const noexcept;
  KirinoStatus status() const noexcept;
  KirinoSourceInfo info() const noexcept;
  void set_status(KirinoStatus) noexcept;

private:
  InputReader reader;
};
} // namespace kirino
