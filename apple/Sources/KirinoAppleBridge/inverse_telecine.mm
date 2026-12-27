// SPDX-License-Identifier: MPL-2.0
#include "inverse_telecine.hpp"
#include "telecine_image.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <cmath>

namespace kirino::apple {
namespace {
CMTime film_duration() { return CMTimeMake(1001, 24000); }

bool eligible(const KirinoFrame &frame, size_t limit) {
  const auto &v = frame.view;
  if (!v.pts.valid || v.pts.timescale <= 0 || v.pts_estimated || !v.duration.valid ||
      v.duration.timescale <= 0 ||
      CMTimeCompare(CMTimeMake(v.duration.value, v.duration.timescale), CMTimeMake(1001, 30000)) !=
          0 ||
      (v.field_order != KIRINO_FIELD_TOP_FIRST && v.field_order != KIRINO_FIELD_BOTTOM_FIRST) ||
      !frame.native || frame.native->repeat_pict || v.bit_depth != 8 || v.colour_transfer == 16 ||
      v.colour_transfer == 18 || v.width <= 0 || v.width % 2 || v.height <= 0 || v.height % 4)
    return false;
  if (v.hardware) {
    auto pixel = reinterpret_cast<CVPixelBufferRef>(frame.native->data[3]);
    return pixel && CVPixelBufferGetIOSurface(pixel) && CVPixelBufferGetDataSize(pixel) > 0 &&
           CVPixelBufferGetDataSize(pixel) <= limit;
  }
  if ((v.pixel_format != KIRINO_PIXEL_YUV420P && v.pixel_format != KIRINO_PIXEL_NV12) ||
      !v.planes || v.plane_count > 3)
    return false;
  for (size_t i = 0; i < v.plane_count; ++i) {
    if (v.planes[i].size > limit)
      return false;
    limit -= v.planes[i].size;
  }
  return true;
}

bool same_layout(const KirinoFrame &a, const KirinoFrame &b) {
  const auto &x = a.view, &y = b.view;
  if (x.width != y.width || x.height != y.height || x.field_order != y.field_order ||
      x.hardware != y.hardware || x.pixel_format != y.pixel_format)
    return false;
  if (!x.hardware)
    return true;
  auto left = reinterpret_cast<CVPixelBufferRef>(a.native->data[3]);
  auto right = reinterpret_cast<CVPixelBufferRef>(b.native->data[3]);
  if (CVPixelBufferGetPixelFormatType(left) != CVPixelBufferGetPixelFormatType(right))
    return false;
  auto l = CVBufferCopyAttachment(left, kCVImageBufferCleanApertureKey, nullptr);
  auto r = CVBufferCopyAttachment(right, kCVImageBufferCleanApertureKey, nullptr);
  bool same = (!l && !r) || (l && r && CFEqual(l, r));
  if (l)
    CFRelease(l);
  if (r)
    CFRelease(r);
  return same;
}
} // namespace

bool InverseTelecine::on_known_grid() const {
  if (known.phase == telecine::Phase::none || known.epoch != epoch)
    return false;
  // Coded film pictures can leave timestamps rounded by a tick.
  const auto elapsed = CMTimeGetSeconds(CMTimeSubtract(start, known.start));
  return std::abs(std::remainder(elapsed, 5 * 1001 / 30000.0)) < 0.001;
}

// Count a cycle on the known grid as agreeing or contradicting. Still cycles
// agree, but only motion can complete the trust that an interruption cost.
bool InverseTelecine::agrees() {
  const auto support = telecine::support(differences, known.phase);
  // Fine lines within a drawing resemble combing. They are harmless when no
  // drawing changes inside a picture.
  if (support == telecine::Support::none ||
      (!telecine::changes_between_pictures(differences, known.phase) && !intact(known.phase))) {
    known.agreed = 0;
    return false;
  }
  if (known.agreed + 1 < trusted || support == telecine::Support::motion)
    known.agreed = std::min(known.agreed + 1, trusted);
  return known.agreed == trusted;
}

bool InverseTelecine::intact(telecine::Phase pattern) const {
  const bool bottom = frames.front()->view.field_order == KIRINO_FIELD_BOTTOM_FIRST;
  size_t i = 0;
  for (size_t n = 0; n < 4; ++n) {
    const auto count = telecine::inputs(pattern, n);
    TelecineImage a, b;
    if (!a.read(*frames[i]) || (count == 2 && !b.read(*frames[i + 1])) ||
        !telecine::clean(a.picture(), count == 2 ? b.picture() : a.picture(), bottom))
      return false;
    i += count;
  }
  return true;
}

bool InverseTelecine::bind_clocks(telecine::Phase pattern) {
  if (std::none_of(frames.begin(), frames.end(), [](const auto &f) { return f->clock; }))
    return true;
  // Picture n covers part of input n and n+1, even when both fields are
  // already together in one of them. Do not bridge a clock discontinuity.
  size_t source = 0;
  for (size_t n = 0; n < clocks.size(); ++n) {
    auto pts = CMTimeAdd(start, CMTimeMultiply(film_duration(), int32_t(n)));
    clocks[n] = timing::bind_film_clock(frames[n]->clock, frames[n + 1]->clock, source != n,
                                        {pts.value, pts.timescale, epoch, true},
                                        {1001, 24000, epoch, true});
    if (!clocks[n]) {
      clocks = {};
      return false;
    }
    source += telecine::inputs(pattern, n);
  }
  return true;
}

void InverseTelecine::push(Frame frame, size_t max_bytes) {
  using telecine::Phase;
  const auto &v = frame->view;
  if (!eligible(*frame, max_bytes / 5)) {
    // Coded film pictures interrupt the interlaced run, not its cadence.
    if (v.field_order != KIRINO_FIELD_PROGRESSIVE)
      known.agreed = 0;
    frames.push_back(std::move(frame));
    release();
    return;
  }
  auto pts = CMTimeMake(v.pts.value, v.pts.timescale);
  // The decoder changes format_id for field order, geometry, color and layout.
  const bool interrupted = !CMTIME_IS_NUMERIC(next);
  bool continuous =
      !interrupted && epoch == v.epoch && format == v.format_id && CMTimeCompare(pts, next) == 0;
  if (continuous && !frames.empty()) {
    TelecineImage previous, current;
    continuous = same_layout(*frames.back(), *frame) && previous.read(*frames.back()) &&
                 current.read(*frame);
    if (continuous)
      differences[frames.size() - 1] = telecine::compare(
          previous.picture(), current.picture(), v.field_order == KIRINO_FIELD_BOTTOM_FIRST);
  }
  if (!continuous) {
    if (!interrupted)
      known.agreed = 0;
    release();
  }
  next = CMTimeAdd(pts, CMTimeMake(1001, 30000));
  epoch = v.epoch;
  format = v.format_id;
  frames.push_back(std::move(frame));
  if (remaining || frames.size() < 5)
    return;

  auto pattern = telecine::phase(differences, expected);
  const auto &first = frames.front()->view.pts;
  start = CMTimeMake(first.value, first.timescale);
  auto end = CMTimeAdd(start, CMTimeMultiply(film_duration(), 4));
  const bool aligned = CMTIME_IS_NUMERIC(end) && CMTIME_IS_NUMERIC(next) &&
                       !CMTIME_HAS_BEEN_ROUNDED(end) && !CMTIME_HAS_BEEN_ROUNDED(next) &&
                       CMTimeCompare(end, next) == 0;
  bool confirmed = aligned && on_known_grid() && agrees();
  if (confirmed) {
    pattern = known.phase;
  } else {
    if (!aligned || pattern == Phase::none || !intact(pattern)) {
      expected = Phase::none;
      remaining = 1;
      std::rotate(differences.begin(), differences.begin() + 1, differences.end());
      return;
    }
    confirmed = pattern == expected;
  }
  restoring = confirmed && bind_clocks(pattern);
  remaining = restoring ? 4 : 5;
  expected = pattern;
  if (restoring)
    known = {pattern, start, epoch, trusted};
}

void InverseTelecine::finish() {
  // This can follow damaged or missing pictures, which may hide an edit.
  known.agreed = 0;
  release();
}

void InverseTelecine::release() {
  remaining = frames.size();
  expected = telecine::Phase::none;
  next = kCMTimeInvalid;
  restoring = false;
}

InverseTelecine::Output InverseTelecine::front() const {
  if (!restoring)
    return {frames.front().get(), nullptr, kCMTimeInvalid, kCMTimeInvalid, 1, {}};
  const auto index = 4 - remaining;
  auto count = telecine::inputs(expected, index);
  return {frames.front().get(),
          frames[count - 1].get(),
          CMTimeAdd(start, CMTimeMultiply(film_duration(), int32_t(index))),
          film_duration(),
          count,
          clocks[index]};
}

void InverseTelecine::pop() {
  const auto count = front().inputs;
  for (size_t i = 0; i < count; ++i)
    frames.pop_front();
  if (--remaining == 0) {
    clocks = {};
    restoring = false;
  }
}
} // namespace kirino::apple
