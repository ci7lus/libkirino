// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "clock_storage.hpp"
#include "kirino/dvr.h"
#include "kirino/timing.h"
#include "si/si_internal.hpp"
#include "timestamp_domain.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <span>

namespace kirino::timing {
using kirino::analysis::Reservation;

struct IntervalState {
  KirinoClockIntervalView view{};
  int64_t utc_lower_offset = INT64_MIN, utc_upper_offset = INT64_MAX;
  KirinoClockAnchorView lower_witness{}, upper_witness{};
  bool has_pcr = false, has_utc = false, ambiguous = false, anchor_evicted = false;
};

struct PFPublication {
  std::unique_ptr<Reservation> reservation;
  uint16_t eit_pid = 0;
  KirinoObservationID observation{};
  uint16_t tsid = 0, onid = 0, sid = 0;
  KirinoServiceID service{};
  uint64_t offset = 0, sequence = 0;
  uint64_t interval_id = 0, clock_generation = 0;
  std::optional<int64_t> receive_upper_us;
  std::array<std::optional<uint64_t>, 2> section_offsets;
  uint8_t version = 0;
  std::shared_ptr<const kirino::analysis::Content> content;
};

struct PFEviction {
  KirinoServiceID service{};
  uint16_t onid = 0, tsid = 0, sid = 0;
  uint64_t interval_id = 0, offset = 0;
  int64_t receive_upper_us = 0;
};

struct PFHistory {
  std::unique_ptr<Reservation> reservation;
  std::vector<PFEviction> evicted_l;
  std::vector<std::shared_ptr<const PFPublication>> publications;
  std::vector<KirinoServiceID> evicted_services;
};

bool checked_add(int64_t, int64_t, int64_t &) noexcept;
bool checked_sub(int64_t, int64_t, int64_t &) noexcept;
KirinoTime micros(int64_t) noexcept;
} // namespace kirino::timing

struct KirinoClockJournalIdentity {
  kirino::timing::ClockReservation reservation;
};

namespace kirino::timing {
struct MMTClockRoot;
struct MMTClockHistory;
struct MMTPFPublication;
} // namespace kirino::timing

struct TSClockPayload {
  uint16_t tsid = 0, sid = 0, pid = 0;
  std::optional<uint16_t> onid;
  uint64_t raw_pts = 0, pts_offset = 0;
};

struct MMTMediaClockBinding {
  kirino::timing::ClockReservation reservation;
  std::shared_ptr<const kirino::mmt::TrackConfiguration> configuration;
  KirinoMMTMappingReceiptsView used_receipts{};
};

struct KirinoClockEvidence : std::enable_shared_from_this<KirinoClockEvidence> {
  kirino::timing::ClockAllocator budget;
  kirino::timing::ClockReservation reservation;
  std::shared_ptr<const KirinoClockJournalIdentity> journal;
  uint64_t retained_serial = 0;
  KirinoClockPointView point{};
  std::variant<TSClockPayload, std::shared_ptr<const kirino::timing::MMTClockRoot>> source;

  TSClockPayload &ts() { return std::get<TSClockPayload>(source); }

  const TSClockPayload &ts() const { return std::get<TSClockPayload>(source); }

  std::shared_ptr<const MMTMediaClockBinding> mmt_binding;
  int64_t begin_us = 0, end_us = 0, clock_offset_us = 0;
  uint64_t native_epoch = 0, presentation_epoch = 0;
  std::shared_ptr<const KirinoClockEvidence> origin;
};

struct KirinoClockSnapshot {
  kirino::timing::ClockReservation reservation;
  std::unique_ptr<kirino::analysis::Reservation> handle_reservation;
  std::atomic<size_t> refs{1};
  KirinoClockSnapshotView view{};
  std::vector<kirino::timing::IntervalState> states;
  std::vector<KirinoClockIntervalView> intervals;
  std::vector<KirinoClockAnchorView> anchors;
  std::vector<std::shared_ptr<const KirinoClockEvidence>> evidence;
  std::vector<KirinoClockPointView> points;
  kirino::timing::ClockAllocator budget;
  std::shared_ptr<const KirinoClockEvidence> media_scope_evidence;
  // Owns the bytes that view.recording_origin.transport points to.
  std::shared_ptr<const void> recording_origin_owner;
  uint64_t media_native_epoch = 0;
  std::shared_ptr<const kirino::timing::MMTClockHistory> mmt_history;
};

struct KirinoPublishedInterval {
  kirino::timing::IntervalState state;
  kirino::timing::ClockReservation reservation;
};

struct KirinoClockPublication {
  kirino::timing::ClockReservation reservation;
  std::atomic<size_t> refs{1};
  KirinoObservationID observation{};
  uint64_t revision = 0, first_serial = 1, last_serial = 0;
  std::optional<uint64_t> observation_floor;
  bool source_origin_proven = false;
  KirinoRecordingOriginView recording_origin{};
  std::shared_ptr<const KirinoClockJournalIdentity> journal;
  std::vector<std::shared_ptr<const KirinoPublishedInterval>> intervals;
  std::shared_ptr<const KirinoClockEvidence> media_scope_evidence;
  // Owns the bytes that recording_origin.transport points to.
  std::shared_ptr<const void> recording_origin_owner;
  uint64_t media_native_epoch = 0;
  std::shared_ptr<const kirino::timing::MMTClockHistory> mmt_history;
  kirino::timing::ClockAllocator budget;
};

struct KirinoProgramProjection {
  kirino::timing::ClockReservation reservation;
  std::atomic<size_t> refs{1};
  KirinoProgramProjectionView view{};
  std::shared_ptr<const kirino::timing::PFPublication> publication;
  std::shared_ptr<const KirinoClockEvidence> evidence;
  std::shared_ptr<const KirinoClockEvidence> media_scope_evidence;
  uint64_t media_native_epoch = 0;
  std::shared_ptr<const kirino::timing::MMTClockHistory> mmt_history;
  std::shared_ptr<const kirino::timing::MMTPFPublication> mmt_publication;
};

namespace kirino::timing {
std::shared_ptr<const KirinoClockEvidence>
bind_packet_clock(std::shared_ptr<const KirinoClockEvidence>, KirinoTime pts, KirinoTime duration,
                  uint64_t native_epoch);
std::shared_ptr<const KirinoClockEvidence>
bind_media_clock(std::shared_ptr<const KirinoClockEvidence>, KirinoTime pts, KirinoTime duration,
                 uint64_t native_epoch, uint64_t presentation_epoch = 0, bool exact_frame = false);
// A restored 3:2 picture spans parts of two successive presentation intervals.
// Keep the provenance of the first input supplying pixels for this picture.
std::shared_ptr<const KirinoClockEvidence>
bind_film_clock(const std::shared_ptr<const KirinoClockEvidence> &left,
                const std::shared_ptr<const KirinoClockEvidence> &right, bool use_right,
                KirinoTime pts, KirinoTime duration);
KirinoClockStamp evidence_stamp(const std::shared_ptr<const KirinoClockEvidence> &);
KirinoClockPointView project_clock(const KirinoClockEvidence &, const IntervalState *,
                                   std::optional<int64_t> at = {});

class ClockJournal {
  struct Interval {
    std::unique_ptr<Reservation> reservation;
    IntervalState state;
    std::shared_ptr<const KirinoPublishedInterval> published;
  };

  struct Anchor {
    std::unique_ptr<Reservation> reservation;
    KirinoClockAnchorView view{};
    std::shared_ptr<const kirino::analysis::SectionData> section;
  };

  struct PendingUTC {
    std::unique_ptr<Reservation> reservation;
    std::shared_ptr<const kirino::analysis::SectionData> section;
    uint64_t offset = 0, before_offset = 0, interval = 0;
    int64_t before = 0, utc = 0;
    uint8_t table = 0;
  };
  enum class PayloadContinuity { next, duplicate, gap };

  struct PayloadHistory {
    std::array<uint8_t, 184> bytes{};
    size_t size = 0;
    int cc = -1;
    bool start = false;

    PayloadContinuity compare(std::span<const uint8_t> payload, int next_cc,
                              bool next_start) const {
      if (cc < 0)
        return PayloadContinuity::next;
      if (cc == next_cc && start == next_start && size == payload.size() &&
          std::equal(payload.begin(), payload.end(), bytes.begin()))
        return PayloadContinuity::duplicate;
      return ((cc + 1) & 15) == next_cc ? PayloadContinuity::next : PayloadContinuity::gap;
    }

    void remember(std::span<const uint8_t> payload, int next_cc, bool next_start) {
      std::copy(payload.begin(), payload.end(), bytes.begin());
      size = payload.size();
      cc = next_cc;
      start = next_start;
    }
  };

  struct PES {
    std::array<uint8_t, 264> data{};
    PayloadHistory continuity;
    size_t used = 0, wanted = 9;
    uint64_t offset = 0, pts_offset = 0, sequence = 0;
    bool active = false;
    std::unique_ptr<Reservation> reservation;
  };

  struct Track {
    uint16_t pid = 0;
    KirinoTrackID id{};
    bool media = false;

    bool operator==(const Track &other) const {
      return pid == other.pid && id.value == other.id.value && media == other.media;
    }
  };

  kirino::analysis::TSState &analysis;
  std::unique_ptr<Reservation> reservation;
  std::deque<Interval> intervals;
  std::deque<std::shared_ptr<const Anchor>> anchors;
  std::deque<std::shared_ptr<const KirinoClockEvidence>> points;
  ClockReservation reserve_pts_evidence();
  std::deque<PendingUTC> pending_utc;
  std::map<uint16_t, PES> pes;
  std::array<Track, 256> tracks{};
  size_t track_count = 0;

  struct HeadPTS {
    uint16_t pid = 0;
    uint64_t pts = 0, offset = 0;
  };

  std::array<HeadPTS, 256> head_pts{};
  size_t head_pts_count = 0;
  void resolve_head_pts();

  uint64_t origin_continuity() const {
    return (analysis.summary.observation.acquisition_epoch << 32) | serial;
  }

  uint16_t sid = 0, tsid = 0, pcr_pid = 0x1fff;
  std::optional<uint16_t> onid;
  KirinoServiceID service{};
  uint64_t serial = 0, revision = 0, point_serial = 0;
  std::shared_ptr<const KirinoClockJournalIdentity> journal;
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)>
      publication_cache{nullptr, kirino_clock_publication_release};
  bool first_packet = false, origin = false, origin_set = false, has_break = false,
       origin_continuity_lost = false, limited = false;
  bool available = false;
  kirino::time::TimestampNormalizer pcr_time{{{1, 90000}, 33}};
  std::optional<uint64_t> last_pcr_raw;
  std::optional<KirinoDVRClockBinding> dvr_seed;
  void seed_pcr_time();

  struct PCRPoint {
    uint64_t interval = 0, offset = 0;
    int64_t time = 0;
  };

  std::array<PCRPoint, 32> recent_pcr{};
  size_t recent_count = 0, recent_head = 0;

  struct OriginPCR {
    uint16_t pid = 0;
    PCRPoint first{}, last{};
    kirino::time::TimestampNormalizer time{{{1, 90000}, 33}};
    std::optional<uint64_t> raw;
    PayloadHistory continuity;
  };

  std::optional<OriginPCR> origin_pcr;
  std::optional<int64_t> origin_clock;
  uint64_t origin_interval = 0;
  void finish_utc(const PendingUTC &, const PCRPoint &);
  void drop_anchor();
  std::optional<uint16_t> selected_sid;
  std::deque<std::shared_ptr<const PFPublication>> pf;
  uint64_t pf_generation = 0;
  std::shared_ptr<const PFHistory> history_cache;
  std::array<KirinoServiceID, 256> evicted_pf_services{};
  size_t evicted_pf_count = 0;
  std::array<PFEviction, 256> evicted_l{};
  size_t evicted_l_count = 0;

  struct PFRepeat {
    kirino::analysis::TableKey key{};
    KirinoServiceID service{};
    std::array<std::shared_ptr<const kirino::analysis::SectionData>, 2> sections;
    uint8_t mask = 0;
  };

  std::array<PFRepeat, 2> repeats;
  KirinoServiceID pf_service(const kirino::analysis::TableKey &, uint64_t) const;
  std::unique_ptr<KirinoClockSnapshot, decltype(&kirino_clock_snapshot_release)> cache{
      nullptr, kirino_clock_snapshot_release};
  void changed();
  void invalidate_history();
  std::optional<int64_t> pf_receive_time(uint64_t, uint64_t) const;
  void resolve_pf();
  void ensure_interval();
  void observe_pcr(uint64_t, uint16_t, uint64_t);
  void observe_pes(std::span<const uint8_t>, uint64_t, uint64_t, uint64_t, uint16_t, uint8_t, bool);
  void publish_pts(PES &, uint16_t);
  void refresh_available();

public:
  explicit ClockJournal(kirino::analysis::TSState &);
  bool seed_dvr(const KirinoDVRClockBinding &);
  bool matches_dvr(const KirinoDVRClockBinding &) const;

  bool has_dvr_binding() const { return dvr_seed.has_value(); }

  bool accepts_dvr_service(uint16_t value) const {
    const auto selected = selected_sid.value_or(analysis.selected_sid);
    return !selected || selected == value;
  }

  void recording_origin_changed();
  void configure();

  void select(uint16_t value) {
    if (dvr_seed && value != dvr_seed->ts_service_id) {
      dvr_seed.reset();
      analysis.dvr_recording_origin.reset();
      recording_origin_changed();
    }
    selected_sid = value;
    configure();
  }

  void observe(std::span<const uint8_t>, uint64_t, uint64_t);
  void utc(const std::shared_ptr<const kirino::analysis::SectionData> &, uint64_t, uint8_t);
  void discontinuity();
  void reset(uint64_t);
  void pressure();
  bool reclaim_points();
  void first_offset(uint64_t);
  void remember_pf(const kirino::analysis::TableKey &, uint64_t);
  void reobserve_pf(const kirino::analysis::TableKey &, uint64_t, uint8_t);
  bool drop_pf();
  std::shared_ptr<const PFHistory> history();
  KirinoAcquisitionItem acquisition() const;

  uint64_t current_revision() const { return revision; }

  KirinoClockSnapshot *snapshot();
  KirinoClockPublication *publication();
  std::shared_ptr<const KirinoClockEvidence> packet_evidence(uint64_t, uint16_t, uint64_t) const;
  KirinoTime observation_time(uint64_t offset, const KirinoClockEvidence &) const;
};

template <class F> void clock_attempt(kirino::analysis::TSState &a, F &&f) {
  if (!a.clocks)
    return;
  try {
    f(*a.clocks);
  } catch (const kirino::analysis::Limit &) {
    if (a.config.mode == KIRINO_ANALYSIS_FINITE)
      throw;
    a.clocks->pressure();
  }
  a.summary.clock_mapping = a.clocks->acquisition();
  a.summary.clock_mapping_revision = a.clocks->current_revision();
}
} // namespace kirino::timing
