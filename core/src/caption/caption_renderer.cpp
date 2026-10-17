// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include <cmath>
#include <limits>
using namespace aribcaption;

KirinoStatus KirinoCaption::render(KirinoTime now, int w, int h, KirinoCaptionImage &out) {
  if (now.epoch != config.epoch)
    return KIRINO_CANCELLED;
  int64_t pts = 0;
  if (!kirino::caption::milliseconds(now, pts) || w <= 0 || h <= 0)
    return KIRINO_INVALID_DATA;
  if (w > 1920 || h > 1080 || uint64_t(w) * uint64_t(h) > 1920 * 1080)
    return KIRINO_LIMIT;
  out.view.epoch = config.epoch;
  out.view.width = w;
  out.view.height = h;
  out.view.start.epoch = out.view.end.epoch = config.epoch;
  size_t index = 0;
  Document *chosen = nullptr;
  for (size_t i = 0; i < timeline.size(); ++i) {
    if (timeline[i].caption->pts > pts)
      break;
    chosen = &timeline[i];
    index = i;
  }
  if (!chosen)
    return KIRINO_OK;
  const auto &caption = *chosen->caption;
  int64_t end = INT64_MAX;
  if (caption.wait_duration != DURATION_INDEFINITE) {
    if (caption.wait_duration < 0 || caption.pts > INT64_MAX - caption.wait_duration)
      return KIRINO_INVALID_DATA;
    end = caption.pts + caption.wait_duration;
  }
  if (index + 1 < timeline.size())
    end = std::min(end, timeline[index + 1].caption->pts);
  out.view.start = {caption.pts, 1000, config.epoch, true};
  out.view.end = {end, 1000, config.epoch, end != INT64_MAX};
  out.view.language = caption.iso6392_language_code;
  auto evict = [&] {
    while (index > 0) {
      retained -= timeline.front().charge;
      timeline.pop_front();
      --index;
    }
  };
  if (pts >= end || caption.regions.empty()) {
    renderer.Flush();
    rendered_serial = 0;
    evict();
    return KIRINO_OK;
  }
  size_t estimate = 0;
  for (const auto &r : caption.regions) {
    if (r.width < 0 || r.height < 0)
      return KIRINO_INVALID_DATA;
    auto rw = uint64_t(std::ceil(double(r.width) * w / caption.plane_width)) + 32;
    auto rh = uint64_t(std::ceil(double(r.height) * h / caption.plane_height)) + 32;
    auto bytes = rw * rh * 4;
    if (bytes > config.max_image_bytes || estimate > config.max_image_bytes - bytes)
      return KIRINO_LIMIT;
    estimate += bytes;
  }
  if (w != width || h != height || rendered_serial != chosen->serial) {
    renderer.Flush();
    rendered_serial = 0;
    if (!renderer.SetFrameSize(w, h) || !renderer.AppendCaption(caption))
      return KIRINO_INVALID_DATA;
    width = w;
    height = h;
    rendered_serial = chosen->serial;
  }
  auto status = renderer.Render(pts, out.result);
  if (status == RenderStatus::kError)
    return KIRINO_INVALID_DATA;
  if (status == RenderStatus::kNoImage)
    return KIRINO_OK;
  if (out.result.images.size() > config.max_regions)
    return KIRINO_LIMIT;
  size_t bytes = 0;
  for (const auto &i : out.result.images) {
    if (i.width < 0 || i.height < 0 || i.stride < i.width * 4 ||
        i.pixel_format != PixelFormat::kRGBA8888 || uint64_t(i.stride) * i.height > i.bitmap.size())
      return KIRINO_INVALID_DATA;
    if (i.bitmap.size() > config.max_image_bytes ||
        bytes > config.max_image_bytes - i.bitmap.size())
      return KIRINO_LIMIT;
    bytes += i.bitmap.size();
    out.regions.push_back(
        {i.dst_x, i.dst_y, i.width, i.height, size_t(i.stride), i.bitmap.size(), i.bitmap.data()});
  }
  out.view.regions = out.regions.data();
  out.view.region_count = out.regions.size();
  // Retain the current document for repeat renders; past documents cannot
  // reappear.
  evict();
  return KIRINO_OK;
}
