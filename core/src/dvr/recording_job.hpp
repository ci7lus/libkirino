// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "export_job.hpp"
#include <optional>

namespace kirino::dvr {
struct RecordingIngress {
  mutable std::mutex mutex;
  std::condition_variable ready;
  std::shared_ptr<std::mutex> receive_mutex;
  std::shared_ptr<Lease> lease, storage_lease;
  std::vector<uint8_t> bytes;
  std::vector<KirinoTSSavedRange> intervals;
  std::array<int8_t, 8192> continuity{};
  size_t head = 0, occupied = 0, max_ranges;
  const size_t wake_bytes;
  uint64_t accepted_end, initial_begin, transport_epoch = 1;
  KirinoSourceID source;
  bool ended = false, pending_gap = false, tlv = false;
  KirinoTSWriteEnd end = KIRINO_TS_FINISHED;
  RecordingIngress(std::shared_ptr<Budget>, size_t capacity, size_t ranges, uint64_t cutoff,
                   uint64_t begin, KirinoSourceID);
  void append(std::span<const uint8_t>, uint64_t offset);
  void gap();
  void use_tlv();
  void release_storage();
  void finish(KirinoTSWriteEnd);
  void finish_locked(KirinoTSWriteEnd);
  void wait_for_input();

  struct Batch {
    std::span<const uint8_t> bytes;
    bool tlv;
    std::optional<KirinoTSWriteEnd> end;
  };

  Batch peek() const;
  void acknowledge(size_t);
};

KirinoStatus record_create(KirinoDVR *, const KirinoDVRRecordingStart *, const char *,
                           const KirinoTSWriteOptions *, const FileOps &, KirinoTSWriteJob **,
                           KirinoDVRFailureDetail *detail);
} // namespace kirino::dvr
