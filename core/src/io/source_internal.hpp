// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/source.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace kirino {
class SourceIO {
public:
  explicit SourceIO(const KirinoSource &source);
  ~SourceIO();
  SourceIO(const SourceIO &) = delete;
  SourceIO &operator=(const SourceIO &) = delete;
  void begin(uint64_t byte_limit, uint32_t milliseconds);
  void end();
  void cancel() noexcept;
  void seek_completed() noexcept;
  int read(uint8_t *, int) noexcept;
  int64_t seek(int64_t, int) noexcept;
  bool interrupted() const noexcept;

  KirinoStatus status() const noexcept { return terminal.load(); }

  KirinoSourceInfo info() const noexcept { return capabilities; }

  void set_status(KirinoStatus) noexcept;

private:
  KirinoSource source;
  KirinoSourceInfo capabilities;
  std::atomic<KirinoStatus> terminal{KIRINO_OK};
  uint64_t bytes = 0, limit = 0;
  std::mutex mutex;
  std::condition_variable changed;
  bool stopping = false, armed = false;
  uint64_t generation = 0;
  std::chrono::steady_clock::time_point deadline;
  std::thread watchdog;
  void watch() noexcept;
};
} // namespace kirino
