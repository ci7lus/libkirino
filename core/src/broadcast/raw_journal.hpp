// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "budget.hpp"
#include "si/detail/section_assembler.hpp"
#include <atomic>
#include <deque>
#include <kirino/broadcast_events.h>
#include <optional>

namespace kirino::broadcast {
enum class RawLoss : uint32_t {
  transport = KIRINO_BROADCAST_GAP_TRANSPORT,
  malformed = KIRINO_BROADCAST_GAP_INVALID,
  crc = KIRINO_BROADCAST_GAP_INVALID,
  capacity = KIRINO_BROADCAST_GAP_OVERFLOW,
  history_evicted = KIRINO_BROADCAST_GAP_EVICTED,
  unsupported_header = KIRINO_BROADCAST_GAP_INVALID,
  reset = KIRINO_BROADCAST_GAP_SOURCE_CHANGED
};

struct RawSection {
  uint8_t table_id = 0;
  std::optional<uint16_t> table_id_extension;
  std::optional<uint8_t> version, section_number, last_section_number;
  std::optional<bool> current_next, crc_valid;
  KirinoRawSectionView view{};
  std::vector<std::byte> bytes;
  std::unique_ptr<BroadcastLease> lease;
};

inline uint64_t raw_filter_identity(const KirinoRawRequest &r) {
  return (r.has_pid ? (UINT64_C(1) << 63) | (uint64_t(r.pid) << 8) : 0) |
         (r.has_table_id ? (UINT64_C(1) << 62) | r.table_id : 0);
}

inline uint32_t raw_cursor_gap(const KirinoBroadcastCursor &c, KirinoObservationID observation,
                               uint64_t revision, uint64_t filter) {
  if (c.observation.source.value != observation.source.value ||
      c.observation.acquisition_epoch != observation.acquisition_epoch)
    return KIRINO_BROADCAST_GAP_SOURCE_CHANGED;
  if (c.request_revision != revision || c.filter_identity != filter ||
      c.journal != KIRINO_BROADCAST_RAW_JOURNAL)
    return KIRINO_BROADCAST_GAP_REQUEST_CHANGED;
  return 0;
}

bool raw_table_supported(uint8_t) noexcept;
std::optional<RawLoss> validate_raw(std::span<const std::byte>, RawSection &) noexcept;

struct RawStats {
  uint64_t sequence, loss_revision;
  uint32_t losses;
};

class RawJournal {
  std::shared_ptr<BroadcastBudget> budget_;
  KirinoBroadcastLimits limits_;
  KirinoObservationID observation_;
  uint64_t request_revision_;
  std::deque<std::shared_ptr<const RawSection>> history_;
  mutable std::mutex mutex_;
  uint64_t sequence_ = 0, loss_revision_ = 0;
  uint32_t losses_ = 0;
  size_t retained_bytes_ = 0;

public:
  RawJournal(std::shared_ptr<BroadcastBudget>, KirinoBroadcastLimits, KirinoObservationID,
             uint64_t request_revision);
  void note_loss(RawLoss);
  bool append(TSSectionObservation);
  std::unique_ptr<KirinoRawPage> read(const KirinoRawRequest &) const;
  uint64_t sequence() const;
  RawStats stats() const;
};
} // namespace kirino::broadcast

struct KirinoRawPage {
  std::atomic<size_t> references{1};
  KirinoRawPageView view{};
  std::vector<std::shared_ptr<const kirino::broadcast::RawSection>> owners;
  std::vector<KirinoRawSectionView> sections;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};
