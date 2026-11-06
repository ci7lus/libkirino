// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "kirino/input.h"
#include "storage/retained_budget.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace kirino::catalog {
class Identities;
}

struct KirinoSourceIdentity {
  kirino::storage::RetainedLease reservation;
  std::atomic<size_t> references{1};
  KirinoSourceID id{};
  std::atomic<uint64_t> next_epoch{1};
  std::shared_ptr<kirino::catalog::Identities> catalog;
};

namespace kirino {
inline constexpr uint64_t input_probe_outer_bytes = 256 * 1024;
inline constexpr uint64_t input_probe_inner_bytes = 2 * 1024 * 1024;
// Playback preparation that waits for an MMT context. BS8K repeats its full
// TLV context about every 4.2 MB, so joining live input can need about 13 MB
// when one context is lost; the cap leaves half of the 32 MiB preparation
// budget for demux initialization.
inline constexpr uint64_t input_probe_mmt_context_bytes = 16 * 1024 * 1024;
KirinoStatus create_source_identity(std::shared_ptr<storage::RetainedBudget>,
                                    KirinoSourceIdentity **);
enum class ReadLimit { none, bytes, reads, deadline };
KirinoStatus next_acquisition(KirinoSourceIdentity &, KirinoObservationID &) noexcept;

class InputReader {
public:
  explicit InputReader(const KirinoSource &);
  ~InputReader();
  InputReader(const InputReader &) = delete;
  InputReader &operator=(const InputReader &) = delete;
  void begin(uint64_t bytes, uint64_t reads, uint32_t milliseconds);
  void end();
  void suspend_deadline(bool);
  void cancel() noexcept;
  void seek_completed() noexcept;
  KirinoReadResult read(uint8_t *, size_t) noexcept;
  KirinoSeekResult seek(int64_t, KirinoSeekWhence) noexcept;
  KirinoSourceInfo info() const noexcept;

  KirinoStatus status() const noexcept { return terminal.load(); }

  void set_status(KirinoStatus) noexcept;
  bool interrupted() const noexcept;

  uint64_t read_count() const noexcept { return reads; }

  uint64_t byte_count() const noexcept { return bytes; }

  ReadLimit limit_reason() const noexcept { return limit.load(); }

  bool aliases(const InputReader &other) const noexcept;
  const InputReader *physical_owner() const noexcept;
  InputReader *physical_owner() noexcept;

private:
  KirinoSource source;
  std::atomic<KirinoStatus> terminal{KIRINO_OK};
  std::atomic<ReadLimit> limit{ReadLimit::none};

  void set_limit(ReadLimit reason) noexcept {
    auto expected = ReadLimit::none;
    limit.compare_exchange_strong(expected, reason);
    set_status(KIRINO_LIMIT);
  }

  uint64_t bytes = 0, reads = 0, byte_limit = 0, read_limit = 0;
  bool budget_active = false;
  std::mutex mutex;
  std::condition_variable changed;
  bool stopping = false, armed = false, deadline_suspended = false;
  std::chrono::steady_clock::duration remaining{};
  uint64_t generation = 0;
  std::chrono::steady_clock::time_point deadline;
  std::thread watchdog;
  void watch() noexcept;
};

struct InputClassification {
  KirinoInputOuter outer = KIRINO_OUTER_UNKNOWN;
  KirinoInputInner inner = KIRINO_INNER_UNKNOWN;
  uint32_t candidates = 0, inner_reason = 0;
  uint32_t observed_profiles = 0;
  size_t leading_bytes = 0, packets = 0;
};
enum class ProbeBoundary { more, finite_end };
InputClassification classify_input(std::span<const uint8_t>, ProbeBoundary);
} // namespace kirino

struct KirinoInput {
  std::atomic<size_t> references{1};
  kirino::InputReader reader;
  KirinoSourceIdentity *identity = nullptr;
  KirinoInputConfig config{};
  KirinoInputInfo info{};
  std::vector<uint8_t> prefix;
  size_t prefix_cursor = 0;
  uint64_t cursor = 0;
  std::optional<KirinoStatus> probe_result;
  KirinoInput(const KirinoSource &, KirinoInputConfig);
  ~KirinoInput();
  KirinoStatus probe();
  KirinoReadResult read(uint8_t *, size_t) noexcept;
  KirinoSeekResult seek(int64_t, KirinoSeekWhence) noexcept;
};
