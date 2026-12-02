// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "budget.hpp"
#include "history_index.hpp"
#include "mmt/parser.hpp"
#include <deque>
#include <map>
#include <set>
#include <vector>
struct KirinoSourceIdentity;

namespace kirino::timing {
struct MMTOriginHeadCertificate;
}

namespace kirino::dvr {
struct TLVSink {
  virtual void tlv_packet(std::span<const uint8_t>, uint64_t raw_offset) = 0;
  virtual void tlv_gap(uint64_t raw_offset) = 0;
  virtual ~TLVSink() = default;
};

// Emits complete TLV packets (ARIB STD-B32 part 3: 0x7F, type, 16-bit length).
// Bytes outside a confirmed packet chain are dropped and reported as a gap.
class TLVFramer {
  static constexpr size_t slice = 64 * 1024;
  std::vector<uint8_t> buffer_;
  uint64_t buffer_offset_ = 0, next_ = 0;
  bool started_ = false, synced_ = false;
  void pump(TLVSink &);

public:
  static constexpr size_t max_packet = 4 + 65535;
  static constexpr size_t capacity = max_packet + slice;
  static bool header(std::span<const uint8_t>) noexcept;
  void feed(std::span<const uint8_t>, uint64_t raw_offset, TLVSink &);

  // Drops a partial packet; the next feed must resynchronize.
  void clear() noexcept {
    buffer_.clear();
    started_ = synced_ = false;
  }

  size_t buffered_bytes() const noexcept { return buffer_.size(); }
};

// Indexes MMT access points in retained TLV with an independent parser. An
// access point is playable when the parser's restart receipt (the full IP
// header context and MPT that precede it) is still retained.
class TLVIndex final : public HistoryIndex {
public:
  struct Point {
    uint64_t service, epoch, revision;
    int64_t pts;
    uint64_t begin, end;
    std::optional<uint64_t> bootstrap;
    KirinoTrackID track;
    std::shared_ptr<Lease> lease;
    int32_t timescale;
    KirinoMediaKind kind;
    bool random_access, requires_video;

    bool retained(uint64_t first, uint64_t last) const { return begin >= first && end <= last; }

    bool has_bootstrap(uint64_t first, uint64_t last) const {
      return bootstrap && *bootstrap >= first && retained(first, last);
    }

    KirinoTime time() const noexcept { return {pts, timescale, epoch, true}; }

    bool playback_accessible() const {
      return random_access && (kind == KIRINO_MEDIA_VIDEO || !requires_video);
    }
  };

  // Parser storage, catalog and transient samples for one independent parser.
  // The owner reserves it once in its total budget; restarts reuse it.
  static constexpr size_t parse_bytes = 48 * 1024 * 1024;

private:
  struct Boundary {
    KirinoServiceID service;
    uint64_t epoch, offset;
    std::shared_ptr<Lease> lease;
  };

  // Restart receipts observed in order; the parser itself keeps only the
  // first, previous and latest, which can all be newer than an access unit's
  // timestamp MPT.
  struct Receipt {
    uint64_t service, header_begin;
    mmt::Range mpt;
  };

  static constexpr size_t max_receipts = 64;

  struct Span {
    uint64_t raw_begin, begin, count;
    std::shared_ptr<Lease> lease;
  };

  KirinoDVRLimits limits_;
  const uint64_t dvr_id_;
  uint64_t revision_ = 0, retained_begin_ = 0, epoch_ = 1, epoch_start_ = 0;
  KirinoSourceIdentity *identity_;
  const KirinoSourceID source_;
  std::shared_ptr<Budget> parent_, metadata_;
  std::shared_ptr<Lease> allocation_;
  mmt::Budget parse_budget_;
  std::unique_ptr<mmt::Parser> parser_;
  std::deque<Point> points_;
  std::map<uint64_t, Point> tails_;
  std::map<uint64_t, KirinoTime> kept_;
  std::deque<Boundary> boundaries_;
  std::deque<Span> spans_;
  std::deque<Receipt> receipts_;
  std::shared_ptr<Lease> receipts_lease_;
  std::set<uint64_t> epoch_services_;
  bool protected_window_ = false;
  void restart(uint64_t offset);
  void note_receipt();
  void record(const mmt::Sample &);
  void push(Point);
  std::optional<uint64_t> normalized(uint64_t raw) const;
  uint64_t epoch_at(uint64_t offset) const;

public:
  TLVIndex(KirinoSourceIdentity *, uint64_t dvr_id, const KirinoDVRLimits &,
           std::shared_ptr<Budget>);
  ~TLVIndex() override;
  void observe(std::span<const uint8_t>, uint64_t offset, uint64_t raw_offset,
               uint64_t retained_begin);
  void gap(uint64_t offset);
  void trim(uint64_t retained_begin) noexcept override;
  KirinoDVRPosition position(const Point &) const;

  const std::deque<Point> &points() const noexcept { return points_; }

  size_t point_count() const noexcept { return points_.size() + tails_.size(); }

  template <class F> void each(F &&visit) const {
    for (const auto &p : points_)
      visit(p);
    for (const auto &[track, p] : tails_) {
      (void)track;
      visit(p);
    }
  }

  std::optional<int64_t> timeline_origin() const noexcept { return parser_->timeline_origin(); }

  KirinoStatus admit_live_origin(const timing::MMTOriginHeadCertificate &,
                                 const KirinoDVRClockBinding &, uint64_t raw_anchor,
                                 uint64_t &anchor) const;
  // The playable access point at or before a position, and the newest one.
  const Point *access_point(const KirinoDVRPosition &, uint64_t begin, uint64_t end) const;
  const Point *latest_access_point(uint64_t begin, uint64_t end) const;

  KirinoDVRTransport transport() const noexcept override { return KIRINO_DVR_TRANSPORT_TLV; }

  size_t resident_bytes() const override;

  void protect_window(bool enabled) override { protected_window_ = enabled; }

  uint64_t revision() const override { return revision_; }

  size_t visit_ranges(uint64_t begin, uint64_t end, void *context,
                      void (*emit)(void *, const KirinoDVRRange &)) const override;
  std::optional<uint64_t> position_end(const KirinoDVRPosition &, uint64_t begin,
                                       uint64_t end) const override;
  std::optional<EntryPoint> entry(const KirinoDVRPosition &, uint64_t begin,
                                  uint64_t end) const override;
  bool observed_from(const KirinoDVRPosition &, uint64_t end) const override;
  uint64_t boundary_end(KirinoServiceID, uint64_t epoch, uint64_t end) const override;
  std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>>
  selected_edge(const KirinoDVRPlaybackSelection &, uint64_t begin, uint64_t end) const override;
  uint64_t playable_end(uint64_t begin, uint64_t end) const override;
  std::optional<KirinoDVRPosition> resolve(const KirinoDVRSourcePosition &, bool normalized,
                                           uint64_t begin, uint64_t end) const override;
};
} // namespace kirino::dvr
