// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include "packet_store.hpp"
#include "transport/ts_framer.hpp"
#include <atomic>
#include <condition_variable>
#include <map>

namespace kirino::dvr {
class TransportIndex;
struct RecordingIngress;

struct WriteControl {
  std::atomic<bool> cancelled{false}, terminal{false};
  std::shared_ptr<RecordingIngress> recording;
};
} // namespace kirino::dvr

struct KirinoDVR : kirino::transport::PacketSink {
  std::atomic<size_t> references{1};
  KirinoDVRLimits limits;
  uint64_t id = 0, received_end = 0;
  size_t reader_count = 0;
  uint64_t control_revision = 1;
  bool entry_admission = true;
  KirinoDVRPreparedEntry *prepared_entry = nullptr;
  std::map<uint64_t, std::shared_ptr<kirino::dvr::WriteControl>> jobs;
  KirinoDVRWindowResult window{};
  KirinoSourceIdentity *identity = nullptr;
  KirinoObservationID normalization_observation{};
  std::shared_ptr<kirino::dvr::Budget> budget;
  std::shared_ptr<kirino::dvr::Lease> control;
  std::unique_ptr<kirino::dvr::BytePageRing> store;
  std::unique_ptr<kirino::transport::TSFramer> framer;
  std::unique_ptr<kirino::dvr::TransportIndex> index;
  std::shared_ptr<kirino::dvr::Budget> snapshots, readers, export_pins;
  std::shared_ptr<std::mutex> receive_mutex = std::make_shared<std::mutex>();
  std::mutex &mutex = *receive_mutex;
  std::condition_variable changed;
  KirinoSourceID raw_source{};
  uint64_t reception_id = 0, connection_revision = 0;
  bool fed = false;
  bool finished = false;
  KirinoDVRReason reason = KIRINO_DVR_PENDING;
  KirinoDVRHistoryEnd last_history_end{};
  explicit KirinoDVR(KirinoSourceIdentity *, KirinoDVRLimits);
  ~KirinoDVR();
  void packet(std::span<const uint8_t>, uint64_t, size_t) override;
  void gap(uint64_t) override;
  uint64_t read_begin() const;
  uint64_t read_end() const;
  KirinoStatus clear(bool preserve_reception, KirinoDVRFailureDetail *detail);
  KirinoStatus reset(bool preserve_reception, KirinoDVRFailureDetail *detail,
                     KirinoSourceID raw = {}, uint64_t reception = 0, uint64_t revision = 0);
  std::unique_ptr<KirinoDVRSnapshot> snapshot(KirinoDVRWindowResult);

  void suspend_entry() {
    entry_admission = false;
    ++control_revision;
  }

  void reopen_entry() {
    ++control_revision;
    entry_admission = true;
  }

  void seal_future();
  void seal_history(KirinoDVRReason, uint64_t end);
  void fail_history(KirinoDVRFailureDetail, uint64_t end);
};

struct KirinoDVRBytes {
  std::atomic<size_t> references{1};
  std::shared_ptr<kirino::dvr::Lease> lease;
};

struct KirinoDVRSnapshot {
  std::atomic<size_t> references{1};
  std::shared_ptr<kirino::dvr::Lease> parent_lease, snapshot_lease;
  std::unique_ptr<KirinoDVRRange[]> ranges;
  KirinoDVRSnapshotView view{};
};
