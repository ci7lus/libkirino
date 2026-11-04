// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <kirino/recording.h>
#include <memory>
#include <optional>

namespace kirino::analysis {
struct Budget;
struct Reservation;
} // namespace kirino::analysis

struct KirinoRecordingOrigin {
  std::atomic<size_t> references{1};
  KirinoRecordingOriginView view{};
  KirinoTime anchor_utc{}, established_lower{}, established_upper{};
  KirinoTime assumed_anchor_utc{};
  uint64_t assumed_anchor_offset = 0, assumed_anchor_continuity = 0;
  std::unique_ptr<kirino::analysis::Reservation> reservation;
  ~KirinoRecordingOrigin();
};

namespace kirino::timing {
struct HeadMediaObservation {
  KirinoSourceID source;
  KirinoServiceID service;
  uint16_t ts_service_id, ts_transport_stream_id;
  KirinoTrackID track;
  size_t component_count;
  uint64_t physical_offset;
  KirinoTime time;
  uint64_t continuity_identity;
  bool head_coverage;
};

struct TOTObservation {
  KirinoSourceID source;
  KirinoServiceID service;
  uint64_t physical_offset;
  KirinoTime utc;
  uint64_t continuity_identity;
  bool head_coverage;
};

struct ClockRelation {
  KirinoSourceID source;
  KirinoServiceID service;
  uint64_t physical_offset;
  KirinoTime lower, upper;
  uint64_t continuity_identity;
};

struct AssumedContinuityPolicy {
  bool enabled = false;
  KirinoTime elapsed_limit{};
};

class RecordingOriginState {
  KirinoRecordingOriginView view_{};
  std::shared_ptr<analysis::Budget> budget_;
  std::unique_ptr<analysis::Reservation> reservation_;
  KirinoRecordingOrigin *publication_ = nullptr;

  struct Component {
    KirinoTrackID track{};
    KirinoTime time{};
  };

  struct HeadComponents {
    std::array<Component, 256> values{};
    size_t count = 0;
    uint64_t continuity = 0;
    bool complete = false;
    std::unique_ptr<analysis::Reservation> reservation;
  };

  std::unique_ptr<HeadComponents> head_;
  std::optional<TOTObservation> anchor_;
  std::optional<ClockRelation> relation_;
  std::optional<uint64_t> revalidated_continuity_;
  KirinoTime established_lower_{}, established_upper_{};
  std::optional<TOTObservation> candidate_, assumed_anchor_;
  std::optional<uint64_t> candidate_interval_;
  AssumedContinuityPolicy policy_;
  void resolve();
  void resolve_assumed(const ClockRelation &);
  void changed() noexcept;

public:
  RecordingOriginState() = default;
  ~RecordingOriginState();
  void initialize(KirinoObservationID, uint16_t, std::shared_ptr<analysis::Budget>,
                  AssumedContinuityPolicy = {});
  bool accepts_unanchored_tot() const noexcept;

  const KirinoRecordingOriginView &view() const noexcept { return view_; }

  void observe_head_media(const HeadMediaObservation &);
  void observe_tot(const TOTObservation &);
  void observe_clock_relation(const ClockRelation &);
  void lose_continuity(KirinoRecordingOriginReason);
  void seed(const KirinoRecordingOrigin &);
  KirinoRecordingOrigin *publication();
};
} // namespace kirino::timing
