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
  std::unique_ptr<kirino::analysis::Reservation> reservation;
  ~KirinoRecordingOrigin();
};

namespace kirino::timing {
struct HeadMediaObservation {
  KirinoSourceID source;
  KirinoServiceID service;
  uint16_t ts_service_id, pid;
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

class RecordingOriginState {
  KirinoRecordingOriginView view_{};
  std::shared_ptr<analysis::Budget> budget_;
  std::unique_ptr<analysis::Reservation> reservation_;
  KirinoRecordingOrigin *publication_ = nullptr;

  struct Component {
    uint16_t pid = 0;
    KirinoTime time{};
  };

  std::array<Component, 256> components_{};
  size_t component_count_ = 0;
  std::optional<TOTObservation> anchor_;
  std::optional<ClockRelation> relation_;
  KirinoTime established_lower_{}, established_upper_{};
  void resolve();
  void changed() noexcept;

public:
  RecordingOriginState() = default;
  ~RecordingOriginState();
  void initialize(KirinoObservationID, uint16_t, std::shared_ptr<analysis::Budget>);

  const KirinoRecordingOriginView &view() const noexcept { return view_; }

  void observe_head_media(const HeadMediaObservation &);
  void observe_tot(const TOTObservation &);
  void observe_clock_relation(const ClockRelation &);
  void lose_continuity(KirinoRecordingOriginReason);
  void seed(const KirinoRecordingOriginView &);
  KirinoRecordingOrigin *publication();
};
} // namespace kirino::timing
