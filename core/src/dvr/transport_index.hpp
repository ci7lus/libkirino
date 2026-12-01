// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "access_unit.hpp"
#include "budget.hpp"
#include "history_index.hpp"
#include "history_recording_origin.hpp"
#include "kirino/dvr.h"
#include "si/detail/section_assembler.hpp"
#include "si/si_internal.hpp"
#include "timing/timestamp_domain.hpp"
#include <deque>

namespace kirino::dvr {
struct ProgramTableReceipt {
  std::optional<analysis::TableKey> key;
  uint8_t version = 0, last = 0;

  struct Part {
    std::shared_ptr<const analysis::SectionData> parsed;
    uint64_t begin, end;
  };

  std::map<uint8_t, Part> parts;
  bool complete(uint64_t retained_begin) const;
  uint64_t begin() const;
};

struct BootstrapProof {
  uint64_t begin, pcr_offset, raw_pcr;
  int64_t expanded_pcr;
  bool random_access;
};

struct AccessPoint {
  uint64_t service, epoch, revision;
  int64_t pts;
  uint64_t pes_offset, end_offset, raw_pts;
  std::optional<BootstrapProof> bootstrap;
  std::shared_ptr<Lease> lease;
  uint16_t ts_service_id, pid;
  bool video, requires_video;

  bool retained(uint64_t begin, uint64_t end) const {
    return pes_offset >= begin && end_offset <= end;
  }

  bool has_bootstrap(uint64_t begin, uint64_t end) const {
    return bootstrap && bootstrap->begin >= begin && retained(begin, end);
  }

  bool random_access() const { return bootstrap && bootstrap->random_access; }

  bool playback_accessible() const { return random_access() && (!requires_video || video); }
};

struct RawSpan {
  uint64_t raw_begin, normalized_begin, count;
  size_t stride;
  std::shared_ptr<Lease> lease;
};

class TransportIndex final : public HistoryIndex {
  struct Track {
    uint8_t type;
    PESProbe pes;
    CodecProbe codec;
    std::optional<uint8_t> cc;
    std::optional<uint64_t> bootstrap;
    uint64_t pes_bootstrap = UINT64_MAX;
    std::array<uint8_t, 188> previous{};
    bool has_previous = false;
    std::shared_ptr<Lease> lease;

    Track(uint8_t t, std::shared_ptr<Lease> allocation) : type(t), lease(std::move(allocation)) {}
  };

  struct Program {
    KirinoServiceID service{};
    uint16_t pmt_pid = 0, pcr_pid = 0x1fff;
    uint64_t epoch = 0, epoch_start = 0;
    ProgramTableReceipt pmt;
    std::unique_ptr<HistoryRecordingOrigin> origin;
    time::TimestampNormalizer clock{{{1, 90000}, 33}};
    std::optional<uint64_t> pcr, pcr_offset;
    int64_t expanded_pcr = 0;
    std::map<uint16_t, std::unique_ptr<Track>> tracks;
    std::shared_ptr<Lease> lease;
  };

  KirinoDVRLimits limits_;
  const uint64_t dvr_id_;
  uint64_t revision_ = 0, retained_begin_ = 0, last_epoch_ = 0;
  const KirinoSourceID source_;
  std::shared_ptr<Budget> parent_, metadata_;
  std::shared_ptr<Lease> allocation_, analysis_allocation_, control_allocation_;
  std::unique_ptr<KirinoAnalysis> analysis_;
  std::shared_ptr<Lease> origin_allocation_;
  std::shared_ptr<analysis::Budget> origin_budget_;
  std::unique_ptr<analysis::Reservation> origin_tot_allocation_;
  std::unique_ptr<broadcast::TSSectionExtractor> origin_tot_;
  bool head_continuous_ = true, observed_packet_ = false, initial_pat_seen_ = false;
  ProgramTableReceipt pat_;
  std::map<uint16_t, Program> programs_;
  std::deque<AccessPoint> points_;
  std::deque<RawSpan> spans_;

  struct Boundary {
    KirinoServiceID service;
    uint64_t epoch, next_epoch, offset;
    std::unique_ptr<HistoryRecordingOrigin> origin;
    std::shared_ptr<Lease> lease;
  };

  std::deque<Boundary> boundaries_;
  uint64_t current_offset_ = 0;
  bool protected_window_ = false;
  uint64_t minimum_retained_ = UINT64_MAX;
  void table(const analysis::TableKey &, const analysis::Table &, uint8_t, uint64_t, uint64_t);
  void boundary(Program &);
  void drop_origins() noexcept;
  std::shared_ptr<Lease> reserve_metadata(size_t);
  uint64_t allocate_epoch();
  void complete(Program &, uint16_t pid, Track &, uint64_t end);
  std::optional<int64_t> timestamp(Program &, uint64_t);

public:
  TransportIndex(KirinoSourceIdentity *, uint64_t dvr_id, const KirinoDVRLimits &,
                 std::shared_ptr<Budget>);
  void observe(std::span<const uint8_t>, uint64_t normalized_offset, uint64_t raw_offset,
               size_t stride, uint64_t retained_begin);
  void gap(uint64_t offset);
  void trim(uint64_t retained_begin) noexcept override;
  KirinoDVRPosition position(const AccessPoint &) const;

  const std::deque<AccessPoint> &points() const { return points_; }

  KirinoDVRTransport transport() const noexcept override { return KIRINO_DVR_TRANSPORT_TS; }

  size_t resident_bytes() const override;

  void protect_window(bool enabled) override { protected_window_ = enabled; }

  uint64_t revision() const override { return revision_; }

  size_t visit_ranges(uint64_t begin, uint64_t end, void *context,
                      void (*emit)(void *, const KirinoDVRRange &)) const override;
  const AccessPoint *find(const KirinoDVRPosition &) const;
  const AccessPoint *access_point(const KirinoDVRPosition &, uint64_t begin, uint64_t end) const;
  std::optional<uint64_t> position_end(const KirinoDVRPosition &, uint64_t,
                                       uint64_t) const override;
  std::optional<EntryPoint> entry(const KirinoDVRPosition &, uint64_t begin,
                                  uint64_t end) const override;
  bool observed_from(const KirinoDVRPosition &, uint64_t end) const override;
  uint64_t boundary_end(KirinoServiceID, uint64_t epoch, uint64_t end) const override;
  std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>>
  selected_edge(const KirinoDVRPlaybackSelection &, uint64_t begin, uint64_t end) const override;
  uint64_t playable_end(uint64_t begin, uint64_t end) const override;
  std::optional<KirinoDVRPosition> resolve(const KirinoDVRSourcePosition &, bool normalized,
                                           uint64_t begin, uint64_t end) const override;
  KirinoRecordingOrigin *recording_origin(KirinoServiceID, uint64_t epoch);
  bool history_intervals(const KirinoDVRPosition &, uint64_t begin, uint64_t end,
                         std::vector<KirinoTSSavedRange> &, size_t maximum) const;
  std::optional<std::pair<uint64_t, size_t>> raw_packet(uint64_t normalized) const;
  uint64_t retained_normalized(uint64_t raw_begin, uint64_t fallback) const;
  std::optional<uint64_t> resolve_raw(uint64_t) const;
};
} // namespace kirino::dvr
