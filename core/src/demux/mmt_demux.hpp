// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/demux.h"
#include "mmt/parser.hpp"
#include <memory>

namespace kirino::timing {
class TrackBitrates;
}

namespace kirino::demux {
class MMTDemux final {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  MMTDemux(KirinoInput &, const KirinoDemuxConfig &, mmt::Budget,
           timing::TrackBitrates * = nullptr);
  ~MMTDemux();
  KirinoStatus initialize();
  uint32_t prepare_milliseconds() const noexcept;
  KirinoStatus next(KirinoPacket **, uint32_t milliseconds = 0);
  void cancel() noexcept;
  void suspend_deadline(bool);
  std::unique_ptr<KirinoCatalog> catalog() const;
  KirinoMediaCatalog *media_catalog();
  bool catalog_changed(const KirinoCatalog &) const noexcept;
  KirinoServiceSelectionInfo selection_info() const;
  KirinoAnalysis *analysis() const noexcept;
  KirinoStatus clock_snapshot(KirinoClockSnapshot **);
  KirinoStatus clock_publication(KirinoClockPublication **);
  KirinoStatus prepare_resume(KirinoInput &, const KirinoResumeRequest &, KirinoResumeProof **,
                              KirinoResumeReport &);
  KirinoTransportCapabilities transport_capabilities() const;
  KirinoStatus seek_byte(uint64_t, KirinoByteSeekResult &);
  std::optional<int64_t> timeline_origin() const noexcept;
  KirinoStatus seal_run(uint64_t);
  KirinoStatus poll_run_end(KirinoDemuxRunEnd &);
  KirinoStatus run_buffer_info(uint64_t, KirinoDemuxRunBufferInfo &) const;
  KirinoStatus set_run_buffer_limit(uint64_t id, uint64_t max_bytes) const;
  size_t run_count();
  KirinoStatus run_at(size_t, KirinoDemuxRunView &);
};
} // namespace kirino::demux
