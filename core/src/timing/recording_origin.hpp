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

namespace kirino::timing {
struct MMTOriginHeadCertificate;
}

struct KirinoRecordingOrigin {
  std::atomic<size_t> references{1};
  KirinoRecordingOriginView view{};
  std::shared_ptr<const kirino::timing::MMTOriginHeadCertificate> mmt_head;
  // Keeps the bytes that view.transport points to alive.
  std::shared_ptr<const void> transport_owner;
  KirinoTime anchor_utc{}, anchor_utc_upper{}, established_lower{}, established_upper{};
  KirinoTime assumed_anchor_utc{}, assumed_anchor_utc_upper{};
  uint64_t assumed_anchor_offset = 0, assumed_anchor_continuity = 0;
  std::unique_ptr<kirino::analysis::Reservation> reservation;
  ~KirinoRecordingOrigin();
};

namespace kirino::timing {
std::unique_ptr<KirinoRecordingOrigin> copy_recording_origin(const KirinoRecordingOrigin &,
                                                             std::shared_ptr<analysis::Budget>,
                                                             uint64_t revision);

struct HeadMediaObservation {
  KirinoSourceID source;
  KirinoServiceID service;
  KirinoServiceTransportView transport;
  KirinoTrackID track;
  size_t component_count;
  uint64_t physical_offset;
  KirinoTime time;
  uint64_t continuity_identity;
  bool head_coverage;
  // Owns the bytes that transport points to; empty for a transport without pointers.
  std::shared_ptr<const void> transport_owner{};
};

// The UTC at physical_offset lies in [utc_lower, utc_upper). resolution is the
// anchor's own time resolution; without it the width of the range is used.
struct UTCAnchorObservation {
  KirinoSourceID source;
  KirinoServiceID service;
  uint64_t physical_offset;
  KirinoTime utc_lower, utc_upper;
  uint64_t continuity_identity;
  bool head_coverage;
  KirinoTime resolution{};
};

struct ClockRelation {
  KirinoSourceID source;
  KirinoServiceID service;
  uint64_t physical_offset;
  KirinoTime lower, upper;
  uint64_t continuity_identity;
};

// timestamp_cycle aligns a relation to the 33-bit cycle nearest the media origin.
struct AssumedContinuityPolicy {
  bool enabled = false;
  KirinoTime elapsed_limit{};
  bool timestamp_cycle = true;
};

class RecordingOriginState {
  KirinoRecordingOriginView view_{};
  std::shared_ptr<const void> transport_owner_;
  std::shared_ptr<analysis::Budget> budget_;
  std::unique_ptr<analysis::Reservation> reservation_;
  KirinoRecordingOrigin *publication_ = nullptr;
  std::shared_ptr<const MMTOriginHeadCertificate> mmt_head_;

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
  std::optional<UTCAnchorObservation> anchor_;
  std::optional<ClockRelation> relation_;
  std::optional<uint64_t> revalidated_continuity_;
  KirinoTime established_lower_{}, established_upper_{};
  std::optional<UTCAnchorObservation> candidate_, assumed_anchor_;
  std::optional<uint64_t> candidate_interval_;
  AssumedContinuityPolicy policy_;
  void resolve();
  void resolve_assumed(const ClockRelation &);
  void changed() noexcept;

public:
  RecordingOriginState() = default;
  ~RecordingOriginState();
  void initialize(KirinoObservationID, KirinoServiceTransportView,
                  std::shared_ptr<analysis::Budget>, AssumedContinuityPolicy = {});
  bool accepts_unanchored_anchor() const noexcept;

  const KirinoRecordingOriginView &view() const noexcept { return view_; }

  // Owns the bytes that view().transport points to.
  const std::shared_ptr<const void> &transport_owner() const noexcept { return transport_owner_; }

  // The selected service and its transport before any head media names them.
  void observe_service(KirinoServiceID, KirinoServiceTransportView,
                       std::shared_ptr<const void> transport_owner);
  void observe_head_media(const HeadMediaObservation &);
  // Whether the clock mapping for a pending head anchor contradicts itself;
  // only an origin without an estimate reports it.
  void observe_mapping_conflict(bool conflicting);
  void observe_utc_anchor(const UTCAnchorObservation &);
  void observe_clock_relation(const ClockRelation &);
  void lose_continuity(KirinoRecordingOriginReason);
  void seed(const KirinoRecordingOrigin &);
  void set_mmt_head(std::shared_ptr<const MMTOriginHeadCertificate>);

  bool has_mmt_head() const noexcept { return bool(mmt_head_); }

  KirinoRecordingOrigin *publication();
};
} // namespace kirino::timing
