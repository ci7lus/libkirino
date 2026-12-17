// SPDX-License-Identifier: MPL-2.0
#include "clock_map.hpp"

namespace kirino::timing {
namespace {
bool us(KirinoTime time, int64_t &out) {
  return time.valid && time.timescale > 0 &&
         kirino::time::rescale_to_microseconds(time.value, {1, uint32_t(time.timescale)}, out);
}

std::shared_ptr<const KirinoClockEvidence>
bound(const std::shared_ptr<const KirinoClockEvidence> &parent, int64_t begin, int64_t end,
      int64_t offset, uint64_t native, uint64_t presentation) {
  try {
    const auto bytes = sizeof(KirinoClockEvidence) + clock_allocation_overhead;
    auto allocation = reserve_clock(parent->budget, {0, bytes, bytes, 0});
    auto out = std::make_shared<KirinoClockEvidence>();
    out->budget = parent->budget;
    out->reservation = std::move(allocation);
    out->origin = parent->origin ? parent->origin : parent;
    out->point = parent->point;
    out->source = parent->source;
    out->mmt_binding = parent->mmt_binding;
    out->begin_us = begin;
    out->end_us = end;
    out->clock_offset_us = offset;
    out->native_epoch = native;
    out->presentation_epoch = presentation;
    out->point.stamp = {out.get(), micros(begin), native, presentation};
    out->point.stamp.time.epoch = native;
    return out;
  } catch (const kirino::analysis::Limit &) {
    return {};
  } catch (const std::bad_alloc &) {
    return {};
  }
}
} // namespace

std::shared_ptr<const KirinoClockEvidence>
bind_packet_clock(std::shared_ptr<const KirinoClockEvidence> parent, KirinoTime pts,
                  KirinoTime duration, uint64_t epoch) {
  int64_t begin = 0, length = 0, end = 0, offset = 0;
  if (!parent || !us(pts, begin) || pts.epoch != epoch ||
      !checked_sub(parent->point.stamp.time.value, begin, offset))
    return {};
  end = begin;
  if (us(duration, length) && length > 0 && !checked_add(begin, length, end))
    return {};
  return bound(parent, begin, end, offset, epoch, 0);
}

std::shared_ptr<const KirinoClockEvidence>
bind_media_clock(std::shared_ptr<const KirinoClockEvidence> parent, KirinoTime pts,
                 KirinoTime duration, uint64_t native, uint64_t presentation, bool exact_frame) {
  int64_t begin = 0, length = 0, end = 0;
  if (!parent || !us(pts, begin) || !us(duration, length) || length <= 0 || pts.epoch != native ||
      parent->native_epoch != native || !checked_add(begin, length, end) ||
      begin < parent->begin_us)
    return {};
  if (end > parent->end_us &&
      !(exact_frame && parent->begin_us == parent->end_us && begin == parent->begin_us))
    return {};
  return bound(parent, begin, end, parent->clock_offset_us, native, presentation);
}

std::shared_ptr<const KirinoClockEvidence>
bind_film_clock(const std::shared_ptr<const KirinoClockEvidence> &left,
                const std::shared_ptr<const KirinoClockEvidence> &right, bool use_right,
                KirinoTime pts, KirinoTime duration) {
  if (!left || !right || left->native_epoch != pts.epoch || right->native_epoch != pts.epoch ||
      duration.epoch != pts.epoch || left->presentation_epoch || right->presentation_epoch)
    return {};
  const auto &a = left->point, &b = right->point;
  const auto &l = left->origin ? left->origin : left;
  const auto &r = right->origin ? right->origin : right;
  if (a.kind != b.kind || a.interval_id != b.interval_id || l->journal != r->journal ||
      a.observation.source.value != b.observation.source.value ||
      a.observation.acquisition_epoch != b.observation.acquisition_epoch ||
      a.service.source.value != b.service.source.value || a.service.value != b.service.value ||
      a.track.source.value != b.track.source.value || a.track.value != b.track.value ||
      a.has_media_binding != b.has_media_binding ||
      a.media_observation.source.value != b.media_observation.source.value ||
      a.media_observation.acquisition_epoch != b.media_observation.acquisition_epoch ||
      a.media_configuration_revision != b.media_configuration_revision ||
      left->clock_offset_us != right->clock_offset_us)
    return {};
  int64_t begin = 0, length = 0, end = 0, gap = 0;
  // PTS and duration are independently rounded to microseconds. Exact
  // adjacency has already been checked on the rational decoder timestamps.
  if (!checked_sub(right->begin_us, left->end_us, gap) || gap < -1 || gap > 1 || !us(pts, begin) ||
      !us(duration, length) || length <= 0 || !checked_add(begin, length, end) ||
      begin < left->begin_us || begin >= left->end_us || end <= right->begin_us ||
      end > right->end_us)
    return {};
  return bound(use_right ? right : left, begin, end, left->clock_offset_us, pts.epoch, 0);
}

KirinoClockStamp evidence_stamp(const std::shared_ptr<const KirinoClockEvidence> &e) {
  return e ? e->point.stamp : KirinoClockStamp{};
}
} // namespace kirino::timing
