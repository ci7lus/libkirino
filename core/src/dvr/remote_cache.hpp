// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "packet_store.hpp"
#include "transport/ts_framer.hpp"
#include "transport_index.hpp"
#include <atomic>
#include <mutex>

struct KirinoRemoteCache : kirino::transport::PacketSink {
  std::atomic<size_t> references{1};
  std::mutex mutex;
  KirinoSourceIdentity *identity;
  KirinoDVRLimits limits;
  std::shared_ptr<kirino::dvr::Budget> budget, readers;
  std::shared_ptr<kirino::dvr::Lease> allocation;
  std::unique_ptr<kirino::dvr::BytePageRing> ring;
  std::unique_ptr<kirino::dvr::TransportIndex> index;
  std::unique_ptr<kirino::transport::TSFramer> framer;
  uint64_t normalized = 0, id = 0;
  size_t reader_count = 0;
  bool cancelled = false, valid = true;
  KirinoRemoteCache(KirinoSourceIdentity *, uint64_t, const KirinoDVRLimits &);
  ~KirinoRemoteCache();
  void reset(uint64_t);
  void packet(std::span<const uint8_t>, uint64_t, size_t) override;
  void gap(uint64_t) override;
};

namespace kirino::dvr {
struct RemoteReader {
  KirinoRemoteCache *owner;
  std::shared_ptr<Lease> allocation, reader_allocation;
  std::vector<PageSlice> slices;
  uint64_t begin, end, cursor;
  bool cancelled = false, interrupted = false;
  KirinoDVRReason reason = KIRINO_DVR_AVAILABLE;
  RemoteReader(KirinoRemoteCache *, uint64_t, uint64_t);
  ~RemoteReader();
  KirinoReadResult read(uint8_t *, size_t);
  KirinoSeekResult seek(int64_t, KirinoSeekWhence);
  KirinoSourceInfo info() const;
};
} // namespace kirino::dvr
