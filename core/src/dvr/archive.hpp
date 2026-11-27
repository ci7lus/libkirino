// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include "packet_store.hpp"
#include "tlv_index.hpp"
#include "transport/ts_framer.hpp"
#include <atomic>
#include <condition_variable>
#include <map>

namespace kirino::dvr {
class TransportIndex;
// Chooses the retained transport from the first fed bytes.
std::optional<KirinoDVRTransport> classify(std::span<const uint8_t>, bool final) noexcept;
struct RecordingIngress;

struct WriteControl {
  std::atomic<bool> cancelled{false}, terminal{false};
  std::shared_ptr<RecordingIngress> recording;
  void cancel();
};
} // namespace kirino::dvr

struct KirinoDVR : kirino::transport::PacketSink, kirino::dvr::TLVSink {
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
  std::unique_ptr<kirino::dvr::HistoryIndex> index;
  // TLV history: complete TLV packets at contiguous retained offsets.
  std::unique_ptr<kirino::dvr::TLVFramer> tlv_framer;
  std::shared_ptr<kirino::dvr::Lease> tlv_allocation;
  KirinoDVRTransport transport = KIRINO_DVR_TRANSPORT_TS;
  bool transport_identified = false;
  // Bytes held until the transport is identified; at most classify_bytes.
  static constexpr size_t classify_bytes = 4 * kirino::dvr::TLVFramer::max_packet;
  std::vector<uint8_t> prefix;
  uint64_t prefix_offset = 0;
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
  void tlv_packet(std::span<const uint8_t>, uint64_t) override;
  void tlv_gap(uint64_t) override;
  kirino::dvr::TransportIndex *ts_index() const;
  kirino::dvr::TLVIndex *tlv_index() const;
  std::unique_ptr<kirino::dvr::HistoryIndex> make_index(uint64_t id);
  void identify(KirinoDVRTransport);
  // A recording without history still needs complete TLV packets.
  void framed_recording();
  // Feeds bytes through the identified transport's framer.
  void ingest(std::span<const uint8_t>, uint64_t offset, bool eof);
  void feed(std::span<const uint8_t>, uint64_t offset);
  void flush_prefix(bool final);
  template <class Observe> void retain(std::span<const uint8_t>, Observe &&);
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
  void end_history(KirinoDVRFailureDetail, uint64_t end);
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
