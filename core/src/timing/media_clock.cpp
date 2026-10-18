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
    auto out = std::make_shared<KirinoClockEvidence>();
    out->origin = parent->origin ? parent->origin : parent;
    out->point = parent->point;
    out->tsid = parent->tsid;
    out->sid = parent->sid;
    out->pid = parent->pid;
    out->onid = parent->onid;
    out->raw_pts = parent->raw_pts;
    out->pts_offset = parent->pts_offset;
    out->begin_us = begin;
    out->end_us = end;
    out->clock_offset_us = offset;
    out->native_epoch = native;
    out->presentation_epoch = presentation;
    out->point.stamp = {out.get(), micros(begin), native, presentation};
    out->point.stamp.time.epoch = native;
    out->reservation = std::make_unique<Reservation>(
        parent->reservation->budget, kirino::analysis::Usage{0, sizeof(KirinoClockEvidence) + 64,
                                                             sizeof(KirinoClockEvidence) + 64, 0});
    return out;
  } catch (const kirino::analysis::Limit &) {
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

KirinoClockStamp evidence_stamp(const std::shared_ptr<const KirinoClockEvidence> &e) {
  return e ? e->point.stamp : KirinoClockStamp{};
}
} // namespace kirino::timing
