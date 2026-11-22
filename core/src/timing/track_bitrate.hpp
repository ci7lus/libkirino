// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/demux.h"
#include "timestamp_domain.hpp"
#include <algorithm>
#include <array>
#include <optional>

namespace kirino::timing {
class TrackBitrates {
  struct Slot {
    KirinoTrackBitrate value{};
    std::optional<int64_t> latest;
    int64_t begin = 0;
    uint64_t bytes = 0;
    bool using_dts = false, complete = false;
  };

  std::array<Slot, KIRINO_MAX_TRACK_BITRATES> slots_{};
  KirinoServiceID service_{};
  uint64_t acquisition_ = 0, epoch_ = 0;

  static bool matches(KirinoTrackID a, KirinoTrackID b) noexcept {
    return a.source.value == b.source.value && a.value == b.value;
  }

  static std::optional<int64_t> microseconds(KirinoTime time, uint64_t epoch) noexcept {
    int64_t result = 0;
    if (!time.valid || time.timescale <= 0 || time.epoch != epoch ||
        !kirino::time::rescale_to_microseconds(time.value, {1, uint32_t(time.timescale)}, result))
      return std::nullopt;
    return result;
  }

  static void reset_window(Slot &slot) noexcept {
    slot.latest.reset();
    slot.bytes = 0;
    slot.complete = false;
  }

  bool current_scope(const KirinoPacketView &p) noexcept {
    const auto acquisition = p.observation.acquisition_epoch;
    if (service_.source.value == p.service.source.value &&
        (acquisition < acquisition_ || (acquisition == acquisition_ && p.epoch < epoch_)))
      return false;
    if (service_.source.value != p.service.source.value || service_.value != p.service.value ||
        acquisition != acquisition_ || p.epoch != epoch_) {
      slots_ = {};
      service_ = p.service;
      acquisition_ = acquisition;
      epoch_ = p.epoch;
    }
    return true;
  }

public:
  void clear() noexcept {
    slots_ = {};
    service_ = {};
    acquisition_ = epoch_ = 0;
  }

  void retire(const KirinoDemuxRunView &run) noexcept {
    const auto slot = std::find_if(slots_.begin(), slots_.end(), [&](const Slot &s) {
      return matches(s.value.track, run.track.id) && s.value.epoch == run.epoch &&
             s.value.observation.acquisition_epoch == run.track.observation.acquisition_epoch &&
             s.value.configuration_revision == run.track.configuration_revision;
    });
    if (slot != slots_.end())
      *slot = {};
  }

  void observe(const KirinoPacketView &p) noexcept {
    if (!p.track.value || !current_scope(p))
      return;
    auto slot = std::find_if(slots_.begin(), slots_.end(),
                             [&](const Slot &s) { return matches(s.value.track, p.track); });
    if (slot == slots_.end())
      slot = std::find_if(slots_.begin(), slots_.end(),
                          [](const Slot &s) { return !s.value.track.value; });
    if (slot == slots_.end() || p.configuration_revision < slot->value.configuration_revision)
      return;
    auto &s = *slot;
    if (!s.value.track.value || p.configuration_revision != s.value.configuration_revision) {
      s = {};
      s.value.track = p.track;
      s.value.service = p.service;
      s.value.observation = p.observation;
      s.value.configuration_revision = p.configuration_revision;
      s.value.epoch = p.epoch;
    }

    const auto dts = microseconds(p.dts, p.epoch);
    const auto time = dts ? dts : microseconds(p.pts, p.epoch);
    if (!time || p.corrupt || p.discontinuity || !p.payload_size) {
      reset_window(s);
      return;
    }
    if (s.latest && (dts.has_value() != s.using_dts || *time < *s.latest ||
                     uint64_t(*time) - uint64_t(*s.latest) > 5'000'000))
      reset_window(s);
    if (!s.latest) {
      s.begin = *time;
      s.using_dts = dts.has_value();
    }

    const auto span = uint64_t(*time) - uint64_t(s.begin);
    if (span >= 1'000'000) {
      s.value.begin_us = s.begin;
      s.value.end_us = *time;
      s.value.payload_bytes = s.bytes;
      s.value.bits_per_second = double(s.bytes) * 8'000'000.0 / double(span);
      s.complete = true;
      s.begin = *time;
      s.bytes = 0;
    }
    if (p.payload_size > UINT64_MAX - s.bytes) {
      reset_window(s);
      return;
    }
    s.bytes += p.payload_size;
    s.latest = *time;
  }

  size_t copy(KirinoTrackBitrate *out, size_t capacity) const noexcept {
    size_t count = 0;
    for (const auto &s : slots_) {
      if (!s.complete)
        continue;
      if (out) {
        if (count == capacity)
          break;
        out[count] = s.value;
      }
      ++count;
    }
    return count;
  }
};
} // namespace kirino::timing
