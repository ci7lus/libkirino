// SPDX-License-Identifier: MPL-2.0
#include "seek_rate.hpp"
#include "timestamp_domain.hpp"
#include <limits>

namespace kirino::timing {
namespace {
bool same(const SeekRateScope &a, const SeekRateScope &b) {
  return a.observation.source.value == b.observation.source.value &&
         a.observation.acquisition_epoch == b.observation.acquisition_epoch &&
         a.native_epoch == b.native_epoch && a.service_id == b.service_id &&
         a.track.source.value == b.track.source.value && a.track.value == b.track.value &&
         a.media_revision == b.media_revision;
}

std::optional<int64_t> micros(KirinoTime t, uint64_t epoch) {
  int64_t result = 0;
  if (!t.valid || t.timescale <= 0 || t.epoch != epoch ||
      !kirino::time::rescale_to_microseconds(t.value, {1, uint32_t(t.timescale)}, result))
    return std::nullopt;
  return result;
}
} // namespace

void SeekRateObserver::reset(const SeekRateScope &scope) noexcept {
  if (same(scope_, scope) && !count_ && !previous_ && !basis_)
    return;
  scope_ = scope;
  begin_ = count_ = 0;
  previous_.reset();
  basis_.reset();
  ++revision_;
}

void SeekRateObserver::observe(const SeekRateObservation &observation) noexcept {
  if (!same(scope_, observation.scope))
    reset(observation.scope);
  if (!scope_.observation.source.value || !scope_.observation.acquisition_epoch ||
      !scope_.track.value || scope_.track.source.value != scope_.observation.source.value ||
      observation.physical_offset < 0)
    return;
  const auto dts = micros(observation.dts, scope_.native_epoch);
  const auto pts = micros(observation.pts, scope_.native_epoch);
  const auto time = dts ? dts : pts;
  if (!time)
    return;
  const auto basis = dts ? Basis::dts : Basis::pts;
  if ((basis_ && *basis_ != basis) ||
      (previous_ && (*time < previous_->time || observation.physical_offset < previous_->offset)))
    reset(scope_);
  basis_ = basis;
  Point next{*time, observation.physical_offset, pts ? observation.pts : KirinoTime{}};
  const bool repeated =
      previous_ && (next.time == previous_->time || next.offset == previous_->offset);
  previous_ = next;
  if (repeated)
    return;
  if (count_) {
    const auto &last = at(count_ - 1);
    if (uint64_t(next.time) - uint64_t(last.time) < 1000000 &&
        uint64_t(next.offset) - uint64_t(last.offset) < 256 * 1024)
      return;
  }
  constexpr int64_t window = 60000000;
  const auto cutoff = next.time < std::numeric_limits<int64_t>::min() + window
                          ? std::numeric_limits<int64_t>::min()
                          : next.time - window;
  while (count_ && (at(0).time < cutoff || count_ == points_.size())) {
    begin_ = (begin_ + 1) % points_.size();
    --count_;
  }
  points_[(begin_ + count_) % points_.size()] = next;
  ++count_;
  ++revision_;
}

SeekRateSnapshot SeekRateObserver::snapshot() const noexcept {
  SeekRateSnapshot result{scope_, revision_, std::nullopt};
  if (count_ < 2)
    return result;
  const auto &first = at(0), &last = at(count_ - 1);
  const auto interval = uint64_t(last.time) - uint64_t(first.time);
  if (interval < 1000000 || last.offset <= first.offset)
    return result;
  SeekRateValue value{uint64_t(last.offset) - uint64_t(first.offset), interval, std::nullopt};
  for (size_t n = count_; n > 0; --n) {
    const auto &point = at(n - 1);
    if (point.pts.valid) {
      value.anchor = SeekRateAnchor{point.pts, point.offset};
      break;
    }
  }
  result.value = value;
  return result;
}
} // namespace kirino::timing
