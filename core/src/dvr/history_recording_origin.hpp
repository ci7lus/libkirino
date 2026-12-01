// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "timing/recording_origin.hpp"
#include "timing/timestamp_domain.hpp"
#include <array>
#include <span>
#include <vector>

namespace kirino::dvr {
struct HistoryOriginComponent {
  uint16_t pid;
  uint8_t type;
  KirinoTrackID track;
};

// Reception-only head evidence. It never reads input or changes playback/index clocks.
class HistoryRecordingOrigin {
  struct PayloadContinuity {
    std::array<uint8_t, 184> previous{};
    size_t size = 0;
    int cc = -1;
    bool start = false;
  };

  struct Track {
    HistoryOriginComponent component;
    std::array<uint8_t, 264> header{};
    PayloadContinuity continuity;
    size_t used = 0, wanted = 9;
    uint64_t offset = 0;
    bool active = false;
    std::optional<uint64_t> first_pts;
    std::optional<int64_t> first_us;
  };

  struct PCR {
    uint64_t offset, raw;
    int64_t ticks, us;
  };

  struct PendingUTC {
    uint64_t offset;
    int64_t left;
  };

  std::shared_ptr<analysis::Budget> budget_;
  std::unique_ptr<analysis::Reservation> allocation_, tracks_allocation_;
  timing::RecordingOriginState origin_;
  KirinoServiceID service_;
  KirinoServiceTransportView transport_;
  std::vector<Track> tracks_;
  PayloadContinuity pcr_continuity_;
  std::optional<PCR> pcr_;
  std::array<PCR, 32> recent_pcr_{};
  size_t recent_count_ = 0;
  std::optional<PendingUTC> utc_;
  uint16_t pcr_pid_ = 0x1fff;
  bool configured_ = false, continuous_ = true;
  void resolve_head();
  void header(Track &, std::span<const uint8_t>, uint64_t, bool);

public:
  HistoryRecordingOrigin(KirinoObservationID, KirinoServiceID, KirinoServiceTransportView,
                         std::shared_ptr<analysis::Budget>);
  void configure(uint16_t, std::span<const HistoryOriginComponent>);
  void packet(std::span<const uint8_t>, uint64_t, std::optional<int64_t> expanded_pcr);
  void utc(int64_t seconds, uint64_t offset);
  void boundary();
  KirinoRecordingOrigin *publication(); // Retained, short-lived caller under DVR owner lock.
};
} // namespace kirino::dvr
