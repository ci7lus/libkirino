// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
using namespace kirino::timing;

namespace {
bool same(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

int64_t floor_div(int64_t n, int64_t d) { return n / d - (n % d < 0); }
} // namespace

std::optional<KirinoCaption::ResolvedTime>
KirinoCaption::resolve_time(const Pending &item, const KirinoCaptionFeedClock *clock) const {
  int64_t detected = 0;
  if (!kind() || item.control.mode == 0) {
    auto time = item.detected;
    if (!time.valid && clock && clock->physical_offset == item.physical_offset)
      time = clock->detection_time;
    if (time.epoch != config.epoch || !kirino::caption::milliseconds(time, detected))
      return {};
    auto basis = kind() ? KIRINO_CAPTION_TIME_OBSERVATION : KIRINO_CAPTION_TIME_PES;
    return ResolvedTime{detected, detected, basis};
  }
  if (!clock || !clock->publication)
    return {};
  auto stamp = item.anchor ? item.anchor_stamp : clock->anchor;
  if (!stamp.evidence || (!item.anchor && clock->physical_offset != item.physical_offset))
    return {};
  const auto &pub = *clock->publication;
  const auto &e = *stamp.evidence;
  const auto *root = e.origin ? e.origin.get() : &e;
  if (!same(pub.observation, config.observation) || !same(e.point.observation, pub.observation) ||
      root->journal != pub.journal || root->retained_serial < pub.first_serial ||
      root->retained_serial > pub.last_serial || e.native_epoch != config.epoch ||
      stamp.native_epoch != e.native_epoch || stamp.presentation_epoch != e.presentation_epoch ||
      stamp.time.epoch != e.point.stamp.time.epoch)
    return {};
  auto found = std::find_if(pub.intervals.begin(), pub.intervals.end(), [&](const auto &p) {
    return p->state.view.id == e.point.interval_id &&
           same(p->state.view.observation, pub.observation);
  });
  if (found == pub.intervals.end())
    return {};
  const auto &interval = (*found)->state;
  int64_t at = 0;
  if (!stamp.time.valid || stamp.time.timescale <= 0 ||
      !kirino::time::rescale_to_microseconds(stamp.time.value, {1, uint32_t(stamp.time.timescale)},
                                             at))
    return {};
  auto projected = project_clock(e, &interval, at);
  if (projected.state != KIRINO_PROJECTION_KNOWN)
    return {};
  if (item.physical_offset >= 0 &&
      (uint64_t(item.physical_offset) < interval.view.value.ts.first_pcr_offset ||
       uint64_t(item.physical_offset) > interval.view.value.ts.last_pcr_offset))
    return {};
  constexpr int64_t day = 86400000000LL, jst = 32400000000LL;
  int64_t local = 0;
  if (!checked_add(projected.utc_lower.value, jst, local))
    return {};
  int64_t target = floor_div(local, day) * day - jst;
  if (!checked_add(target, item.control.milliseconds * 1000, target))
    return {};
  int64_t delta = 0;
  if (!checked_sub(target, projected.utc_lower.value, delta))
    return {};
  if (delta > day / 2)
    target -= day;
  if (delta < -day / 2)
    target += day;
  if (item.control.mode == 2) {
    if (!item.offset_ms || !checked_add(target, *item.offset_ms * 1000, target))
      return {};
  }
  int64_t lower = 0, upper = 0;
  if (!checked_sub(target, interval.utc_upper_offset, lower) ||
      !checked_sub(target, interval.utc_lower_offset, upper))
    return {};
  if (lower < interval.view.value.ts.begin.value || upper > interval.view.value.ts.end.value)
    return {};
  if (!checked_sub(lower, e.clock_offset_us, lower) ||
      !checked_sub(upper, e.clock_offset_us, upper))
    return {};
  // Do not schedule before the latest start allowed by the observed UTC bounds.
  return ResolvedTime{floor_div(lower, 1000), upper / 1000 + (upper % 1000 > 0),
                      KIRINO_CAPTION_TIME_BROADCAST};
}

KirinoStatus KirinoCaption::publish_ready(const KirinoCaptionFeedClock *clock) {
  for (auto it = pending.begin(); it != pending.end();) {
    if (kind() && it->control.mode != 0 && !it->anchor && clock &&
        clock->physical_offset == it->physical_offset && clock->anchor.evidence) {
      const auto &e = *clock->anchor.evidence;
      const auto *root = e.origin ? e.origin.get() : &e;
      if (same(e.point.observation, config.observation) && e.native_epoch == config.epoch &&
          clock->anchor.native_epoch == e.native_epoch &&
          clock->anchor.presentation_epoch == e.presentation_epoch &&
          clock->anchor.time.epoch == e.point.stamp.time.epoch &&
          (!clock->publication || root->journal == clock->publication->journal)) {
        it->anchor = e.shared_from_this();
        it->anchor_stamp = clock->anchor;
      }
    }
    auto resolved = resolve_time(*it, clock);
    if (!resolved) {
      bool lost_observation =
          it->control.mode == 0 && !it->detected.valid && it->physical_offset >= 0 && clock &&
          clock->publication && clock->publication->observation_floor &&
          uint64_t(it->physical_offset) < *clock->publication->observation_floor;
      bool lost_anchor = false;
      if (it->anchor && clock && clock->publication) {
        const auto &publication = *clock->publication;
        const auto &root = it->anchor->origin ? *it->anchor->origin : *it->anchor;
        lost_anchor = root.journal == publication.journal &&
                      publication.first_serial <= publication.last_serial &&
                      root.retained_serial < publication.first_serial;
      }
      if (kind() && (lost_observation || lost_anchor)) {
        retained -= it->reservation->documents;
        {
          std::lock_guard lock(budget->mutex);
          auto &count = budget->usage.discarded_pending_statements;
          if (count != UINT64_MAX)
            ++count;
        }
        it = pending.erase(it);
        ++content_revision;
        continue;
      }
      ++it;
      continue;
    }
    auto doc = std::make_shared<kirino::caption::Document>();
    doc->serial = it->serial;
    doc->tag = it->tag;
    doc->start_lower = resolved->lower;
    doc->start_upper = resolved->upper;
    doc->time_basis = resolved->basis;
    doc->text_complete = !(it->caption->flags & aribcaption::kCaptionFlagsIncompleteText);
    for (const auto &r : it->caption->regions)
      for (const auto &ch : r.chars)
        if (ch.type == aribcaption::CaptionCharType::kDRCS)
          doc->text_complete = false;
    it->caption->pts = resolved->upper;
    doc->caption = it->caption;
    doc->reservation = it->reservation;
    auto &items = timeline[doc->tag];
    auto position =
        std::upper_bound(items.begin(), items.end(), doc->caption->pts,
                         [](int64_t pts, const auto &p) { return pts < p->caption->pts; });
    items.insert(position, std::move(doc));
    ++content_revision;
    it = pending.erase(it);
  }
  return KIRINO_OK;
}

KirinoStatus KirinoCaption::update_clock(const KirinoCaptionFeedClock *clock) {
  if (!same(clock->observation, config.observation))
    return KIRINO_CANCELLED;
  if (clock->publication && !same(clock->publication->observation, config.observation))
    return KIRINO_CANCELLED;
  if (clock->detection_time.valid && clock->detection_time.epoch != config.epoch)
    return KIRINO_CANCELLED;
  return publish_ready(clock);
}
