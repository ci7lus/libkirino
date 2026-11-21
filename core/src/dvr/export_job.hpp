// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "archive.hpp"
#include "transport_index.hpp"
#include "ts_writer.hpp"
#include <string>

struct KirinoTSWriteResult {
  std::atomic<size_t> references{1};
  std::shared_ptr<kirino::dvr::Lease> lease;
  std::string destination;
  std::vector<KirinoTSSavedRange> saved_ranges;
  KirinoTSWriteResultView view{};
};

struct KirinoTSWriteJob {
  struct TSReceipt {
    KirinoDVRPosition position;
    uint64_t end_offset;
  };

  struct TLVReceipt {
    KirinoDVRPosition position;
    uint64_t begin, end;
    bool playback_accessible;
  };

  std::atomic<size_t> references{1};
  std::shared_ptr<kirino::dvr::WriteControl> control =
      std::make_shared<kirino::dvr::WriteControl>();
  std::mutex io;
  KirinoDVR *owner = nullptr;
  std::shared_ptr<kirino::dvr::Lease> lease, buffer_lease, pin_quota;
  std::unique_ptr<kirino::dvr::TSWriter> writer;
  KirinoTSWriteResult *result = nullptr;
  std::vector<kirino::dvr::PageSlice> pages;
  std::vector<TSReceipt> receipts;
  std::vector<TLVReceipt> tlv_receipts;
  std::vector<uint8_t> scratch;
  uint64_t cursor = 0, end_offset = 0;
  bool opened = false, terminal = false;
  KirinoTSWriteOptions options{};
  ~KirinoTSWriteJob();
  KirinoStatus step();
  void finish(KirinoTSWriteEnd, int error = 0);
};

namespace kirino::dvr {
KirinoStatus admit_write_locked(KirinoDVR *, const KirinoDVRRange *, const char *,
                                const KirinoTSWriteOptions *, const FileOps &, uint64_t begin,
                                uint64_t end, const AccessPoint *,
                                std::shared_ptr<RecordingIngress>, KirinoTSWriteJob **,
                                KirinoDVRFailureDetail *detail);
KirinoStatus export_create(KirinoDVR *, const KirinoDVRRange *, const char *,
                           const KirinoTSWriteOptions *, const FileOps &, KirinoTSWriteJob **,
                           KirinoDVRFailureDetail *detail);
} // namespace kirino::dvr
