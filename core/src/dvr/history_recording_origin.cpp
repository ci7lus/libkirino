// SPDX-License-Identifier: MPL-2.0
#include "history_recording_origin.hpp"
#include "analysis/budget.hpp"
#include "transport/pes_timestamp.hpp"
#include <algorithm>
#include <limits>

namespace kirino::dvr {
namespace {
KirinoTime micros(int64_t value) { return {value, 1000000, 0, true}; }

std::optional<int64_t> microseconds(int64_t ticks, uint16_t extension = 0) {
  const auto wide = __int128(ticks) * 300 + extension;
  if (wide < INT64_MIN || wide > INT64_MAX)
    return {};
  int64_t result = 0;
  if (!time::rescale_to_microseconds(int64_t(wide), {1, 27000000}, result))
    return {};
  return result;
}
} // namespace

HistoryRecordingOrigin::HistoryRecordingOrigin(KirinoObservationID observation,
                                               KirinoServiceID service,
                                               KirinoServiceTransportView transport,
                                               std::shared_ptr<analysis::Budget> budget)
    : budget_(std::move(budget)), service_(service), transport_(transport) {
  allocation_ =
      std::make_unique<analysis::Reservation>(budget_, analysis::Usage{0, 0, sizeof(*this), 0});
  origin_.initialize(observation, transport_, budget_);
  origin_.observe_service(service_, transport_, {});
}

void HistoryRecordingOrigin::boundary() {
  continuous_ = false;
  utc_.reset();
  origin_.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
}

void HistoryRecordingOrigin::configure(uint16_t pcr,
                                       std::span<const HistoryOriginComponent> components) {
  if (!continuous_)
    return;
  if (configured_) {
    bool same = pcr == pcr_pid_ && components.size() == tracks_.size();
    for (size_t i = 0; same && i < components.size(); ++i)
      same = components[i].pid == tracks_[i].component.pid &&
             components[i].type == tracks_[i].component.type;
    if (!same)
      boundary();
    return;
  }
  if (components.empty() || components.size() > 256) {
    boundary();
    return;
  }
  tracks_allocation_ = std::make_unique<analysis::Reservation>(
      budget_, analysis::Usage{0, 0, components.size() * sizeof(Track), 0});
  tracks_.reserve(components.size());
  for (auto component : components) {
    Track track{};
    track.component = component;
    tracks_.push_back(std::move(track));
  }
  pcr_pid_ = pcr;
  configured_ = true;
}

void HistoryRecordingOrigin::resolve_head() {
  if (!continuous_ || !pcr_ || origin_.view().media_origin.valid)
    return;
  for (auto &track : tracks_) {
    if (!track.first_pts)
      continue;
    if (!track.first_us) {
      if (((*track.first_pts - pcr_->raw) & ((uint64_t(1) << 33) - 1)) == (uint64_t(1) << 32)) {
        boundary();
        return;
      }
      time::TimestampNormalizer normalizer{{{1, 90000}, 33}};
      time::TimestampOutput out;
      if (normalizer.normalize({pcr_->ticks, {}, {}, false}, out) != time::NormalizeStatus::ok ||
          normalizer.normalize({int64_t(*track.first_pts), {}, {}, false}, out) !=
              time::NormalizeStatus::ok ||
          !out.pts_us)
        continue;
      track.first_us = *out.pts_us;
    }
    origin_.observe_head_media({service_.source, service_, transport_, track.component.track,
                                tracks_.size(), track.offset, micros(*track.first_us),
                                origin_.view().continuity_identity, true});
  }
}

void HistoryRecordingOrigin::header(Track &track, std::span<const uint8_t> bytes, uint64_t offset,
                                    bool start) {
  if (track.first_pts)
    return;
  if (start && track.active) {
    boundary();
    return;
  }
  if (start) {
    track.active = true;
    track.used = 0;
    track.wanted = 9;
    track.offset = offset;
  }
  if (!track.active)
    return;
  while (!bytes.empty() && track.used < track.wanted) {
    auto n = std::min(bytes.size(), track.wanted - track.used);
    std::copy_n(bytes.begin(), n, track.header.begin() + track.used);
    track.used += n;
    bytes = bytes.subspan(n);
    if (track.used == 9 && track.wanted == 9) {
      auto &b = track.header;
      auto id = b[3];
      auto length = (unsigned(b[4]) << 8) | b[5];
      if (b[0] || b[1] || b[2] != 1 || !((id >= 0xc0 && id <= 0xef) || id == 0xbd) ||
          (b[6] & 0xc0) != 0x80 || ((b[7] >> 6) & 3) == 1 || ((b[7] & 0x80) && b[8] < 5) ||
          (length && length < unsigned(3 + b[8]))) {
        track.active = false;
        boundary();
        return;
      }
      track.wanted = 9 + b[8];
      if (track.wanted > track.header.size()) {
        track.active = false;
        boundary();
        return;
      }
    }
  }
  if (track.used == track.wanted) {
    track.active = false;
    // A PES without PTS supplies no head timestamp. Keep waiting for this
    // component's first timestamped PES without losing payload continuity.
    if (!(track.header[7] & 0x80))
      return;
    track.first_pts =
        transport::read_pes_pts(std::span<const uint8_t, 5>(track.header.data() + 9, 5));
    if (!track.first_pts) {
      boundary();
      return;
    }
    resolve_head();
  }
}

void HistoryRecordingOrigin::packet(std::span<const uint8_t> packet, uint64_t offset,
                                    std::optional<int64_t> expanded) {
  if (!continuous_ || !configured_ || packet.size() != 188)
    return;
  const auto pid = uint16_t((packet[1] & 31) << 8 | packet[2]);
  auto track = std::find_if(tracks_.begin(), tracks_.end(),
                            [&](const auto &t) { return t.component.pid == pid; });
  if (pid != pcr_pid_ && track == tracks_.end())
    return;
  size_t at = 4;
  if ((packet[1] & 0x80) || (packet[3] & 0xc0) || (packet[3] & 0x30) == 0) {
    boundary();
    return;
  }
  if (packet[3] & 0x20) {
    if (packet[4] > 183) {
      boundary();
      return;
    }
    at = 5 + packet[4];
    if (packet[4] && (packet[5] & 0x80)) {
      boundary();
      return;
    }
  }
  const bool has_payload = (packet[3] & 0x10) && at < 188;
  const bool start = (packet[1] & 0x40) != 0;
  bool duplicate = false;
  if (has_payload) {
    auto &continuity = track == tracks_.end() ? pcr_continuity_ : track->continuity;
    auto payload = packet.subspan(at);
    auto cc = packet[3] & 15;
    duplicate = continuity.cc == cc && continuity.size == payload.size() &&
                continuity.start == start &&
                std::equal(payload.begin(), payload.end(), continuity.previous.begin());
    if (!duplicate && continuity.cc >= 0 && ((continuity.cc + 1) & 15) != cc) {
      boundary();
      return;
    }
    if (!duplicate) {
      continuity.cc = cc;
      continuity.size = payload.size();
      continuity.start = start;
      std::copy(payload.begin(), payload.end(), continuity.previous.begin());
    }
  }
  if (pid == pcr_pid_ && (packet[3] & 0x20) && packet[4] && (packet[5] & 0x10)) {
    if (packet[4] < 7) {
      boundary();
      return;
    }
    const auto extension = uint16_t((packet[10] & 1) << 8 | packet[11]);
    const auto raw = uint64_t(packet[6]) << 25 | uint64_t(packet[7]) << 17 |
                     uint64_t(packet[8]) << 9 | uint64_t(packet[9]) << 1 | packet[10] >> 7;
    constexpr uint64_t mask = (uint64_t(1) << 33) - 1, half = uint64_t(1) << 32;
    if (extension >= 300 || !expanded || (uint64_t(*expanded) & mask) != raw ||
        (pcr_ && ((raw - pcr_->raw) & mask) >= half)) {
      boundary();
      return;
    }
    auto us = microseconds(*expanded, extension);
    if (!us || (pcr_ && *us < pcr_->us)) {
      boundary();
      return;
    }
    if (utc_) {
      if (offset + 6 > utc_->offset && (!pcr_ || pcr_->offset < utc_->offset))
        origin_.observe_clock_relation({service_.source, service_, utc_->offset, micros(utc_->left),
                                        micros(*us), origin_.view().continuity_identity});
      utc_.reset();
    }
    pcr_ = PCR{offset + 6, raw, *expanded, *us};
    if (!origin_.view().has_anchor) {
      if (recent_count_ == recent_pcr_.size()) {
        std::move(recent_pcr_.begin() + 1, recent_pcr_.end(), recent_pcr_.begin());
        --recent_count_;
      }
      recent_pcr_[recent_count_++] = *pcr_;
    }
    resolve_head();
  }
  if (track != tracks_.end() && has_payload && !duplicate)
    header(*track, packet.subspan(at), offset, start);
}

void HistoryRecordingOrigin::utc(int64_t seconds, uint64_t offset) {
  if (!continuous_ || origin_.view().has_anchor || seconds == INT64_MAX)
    return;
  const PCR *left = nullptr, *right = nullptr;
  for (size_t i = 0; i < recent_count_; ++i) {
    const auto &p = recent_pcr_[i];
    if (p.offset < offset)
      left = &p;
    else if (p.offset > offset && !right)
      right = &p;
  }
  if (!left)
    return;
  origin_.observe_utc_anchor({service_.source,
                              service_,
                              offset,
                              {seconds, 1, 0, true},
                              {seconds + 1, 1, 0, true},
                              origin_.view().continuity_identity,
                              true,
                              {1, 1, 0, true}});
  if (right)
    origin_.observe_clock_relation({service_.source, service_, offset, micros(left->us),
                                    micros(right->us), origin_.view().continuity_identity});
  else
    utc_ = PendingUTC{offset, left->us};
}

KirinoRecordingOrigin *HistoryRecordingOrigin::publication() {
  if (!origin_.view().media_origin.valid)
    return nullptr;
  return origin_.publication();
}
} // namespace kirino::dvr
