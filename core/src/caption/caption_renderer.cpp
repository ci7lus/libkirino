// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include <cmath>
#include <limits>
using namespace aribcaption;

KirinoStatus KirinoCaptionRenderer::render(const KirinoCaptionSnapshot &snapshot,
                                           const KirinoCaptionRenderRequest &request,
                                           KirinoCaptionImage &out) {
  int w = request.width, h = request.height;
  if (w <= 0 || h <= 0)
    return KIRINO_INVALID_DATA;
  if (w > config.max_width || h > config.max_height ||
      uint64_t(w) * uint64_t(h) > config.max_pixels)
    return KIRINO_LIMIT;
  const auto &s = snapshot.view;
  auto budget = snapshot.reservation->budget;
  out.reservation = std::make_unique<kirino::caption::Charge>(budget, sizeof(out), 0, 0, 1);
  out.view.epoch = s.epoch;
  out.view.document_serial = s.document_serial;
  out.view.selection_revision = s.selection_revision;
  out.view.render_revision = request.render_revision;
  out.view.font_revision = request.font_revision;
  out.view.width = w;
  out.view.height = h;
  out.view.start = s.start;
  out.view.end = s.end;
  out.view.language = s.language;
  if (plane != s.plane) {
    renderer = Renderer(context);
    if (!renderer.Initialize(s.plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE ? CaptionType::kSuperimpose
                                                                         : CaptionType::kCaption))
      return KIRINO_UNSUPPORTED;
    plane = s.plane;
  }
  renderer.Flush();
  if (s.state != KIRINO_CAPTION_AVAILABLE || !snapshot.document)
    return KIRINO_OK;
  const auto &caption = *snapshot.document->caption;
  size_t image_limit = std::min(config.max_image_bytes, snapshot.max_image_bytes);
  size_t region_limit = std::min(config.max_regions, snapshot.max_regions);
  size_t estimate = 0;
  for (const auto &r : caption.regions) {
    if (r.width < 0 || r.height < 0)
      return KIRINO_INVALID_DATA;
    auto rw = uint64_t(std::ceil(double(r.width) * w / caption.plane_width)) + 32;
    auto rh = uint64_t(std::ceil(double(r.height) * h / caption.plane_height)) + 32;
    auto bytes = rw * rh * 4;
    if (bytes > image_limit || estimate > image_limit - bytes)
      return KIRINO_LIMIT;
    estimate += size_t(bytes);
  }
  auto workspace = std::make_unique<kirino::caption::Charge>(
      budget, snapshot.document->reservation->documents, 0, estimate);
  out.payload_reservation = std::make_unique<kirino::caption::Charge>(
      budget, 2 * caption.regions.size() * (sizeof(KirinoCaptionRegionView) + sizeof(Image)), 0,
      estimate);

  struct Flush {
    Renderer &renderer;

    ~Flush() { renderer.Flush(); }
  } cleanup{renderer};

  if (!renderer.SetFrameSize(w, h) || !renderer.AppendCaption(caption))
    return KIRINO_INVALID_DATA;
  auto status = renderer.Render(caption.pts, out.result);
  if (status == RenderStatus::kError)
    return KIRINO_INVALID_DATA;
  if (status == RenderStatus::kNoImage)
    return KIRINO_OK;
  if (out.result.images.size() > region_limit)
    return KIRINO_LIMIT;
  size_t bytes = 0;
  for (const auto &i : out.result.images) {
    if (i.width < 0 || i.height < 0 || int64_t(i.stride) < int64_t(i.width) * 4 ||
        i.pixel_format != PixelFormat::kRGBA8888 ||
        uint64_t(i.stride) * uint64_t(i.height) > i.bitmap.size())
      return KIRINO_INVALID_DATA;
    if (i.bitmap.size() > estimate || bytes > estimate - i.bitmap.size())
      return KIRINO_LIMIT;
    bytes += i.bitmap.size();
    out.regions.push_back(
        {i.dst_x, i.dst_y, i.width, i.height, size_t(i.stride), i.bitmap.size(), i.bitmap.data()});
  }
  out.view.regions = out.regions.data();
  out.view.region_count = out.regions.size();
  return KIRINO_OK;
}
