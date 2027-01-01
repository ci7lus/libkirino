// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include <cmath>
#include <cstring>
#include <limits>
using namespace aribcaption;

namespace {
// An SVG background or font is parsed whole before use; larger sources are
// refused rather than parsed.
constexpr size_t kMaxSVGBytes = 1024 * 1024;

struct RegionSize {
  int width, height;
};

// The part of a region that holds its text, never more than declared: a
// broadcast region can be far larger than its text and reach off the screen.
// Strokes and glyphs may extend past the character box, so one more character
// is kept. The origin stays, which leaves every glyph on the same pixels.
RegionSize fitted_size(const CaptionRegion &region) {
  double right = 0, bottom = 0;
  for (const auto &c : region.chars) {
    const double w =
        std::max(double(c.section_width()), double(c.char_width) * double(c.char_horizontal_scale));
    const double h =
        std::max(double(c.section_height()), double(c.char_height) * double(c.char_vertical_scale));
    const double margin = std::max(w, h);
    right = std::max(right, double(c.x) - region.x + w + margin);
    bottom = std::max(bottom, double(c.y) - region.y + h + margin);
  }
  return {int(std::min(std::ceil(right), double(region.width))),
          int(std::min(std::ceil(bottom), double(region.height)))};
}
} // namespace

KirinoStatus KirinoCaptionRenderer::set_fonts(const KirinoCaptionFonts &fonts) {
  auto copy = [](KirinoCaptionFontList list, FontList &out) {
    if (list.family_count > 16 || (list.family_count && !list.families))
      return false;
    for (size_t n = 0; n < list.family_count; ++n) {
      if (!list.families[n])
        return false;
      size_t len = strnlen(list.families[n], 256);
      if (!len || len > 255)
        return false;
      out.emplace_back(list.families[n], len);
    }
    return true;
  };
  FontList common;
  std::vector<std::pair<uint32_t, FontList>> languages;
  if (!copy(fonts.common, common) || fonts.language_count > 8 ||
      (fonts.language_count && !fonts.languages))
    return KIRINO_INVALID_DATA;
  for (size_t n = 0; n < fonts.language_count; ++n) {
    auto &entry = fonts.languages[n];
    if (!entry.language)
      return KIRINO_INVALID_DATA;
    if (std::any_of(languages.begin(), languages.end(),
                    [&](auto &e) { return e.first == entry.language; }))
      return KIRINO_INVALID_DATA;
    FontList list;
    if (!copy(entry.fonts, list))
      return KIRINO_INVALID_DATA;
    languages.emplace_back(entry.language, std::move(list));
  }
  Renderer next(context);
  if (!next.Initialize(plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE ? CaptionType::kSuperimpose
                                                                 : CaptionType::kCaption))
    return KIRINO_UNSUPPORTED;
  renderer = std::move(next);
  common_fonts = std::move(common);
  language_fonts = std::move(languages);
  applied_fonts.clear();
  config.fonts = {};
  context.SetLogcatCallback([this](LogLevel, const char *message) {
    if (std::strstr(message, "family unavailable"))
      ++missing_families;
    if (std::strstr(message, "doesn't contain U+"))
      ++missing_glyphs;
  });
  return KIRINO_OK;
}

KirinoStatus KirinoCaptionRenderer::render(const KirinoCaptionSnapshot &snapshot,
                                           const KirinoCaptionRenderRequest &request,
                                           KirinoCaptionImage &out) {
  int w = request.width, h = request.height;
  if (w <= 0 || h <= 0)
    return KIRINO_INVALID_DATA;
  if (w > config.max_width || h > config.max_height ||
      uint64_t(w) * uint64_t(h) > config.max_pixels)
    return KIRINO_LIMIT;
  int vx = 0, vy = 0, vw = w, vh = h;
  if (request.video_width || request.video_height || request.video_x || request.video_y) {
    vx = request.video_x;
    vy = request.video_y;
    vw = request.video_width;
    vh = request.video_height;
    if (vw <= 0 || vh <= 0 || int64_t(vx) + vw > INT32_MAX || int64_t(vy) + vh > INT32_MAX ||
        int64_t(w) - vx - vw < INT32_MIN || int64_t(h) - vy - vh < INT32_MIN)
      return KIRINO_INVALID_DATA;
    if (vw > config.max_width || vh > config.max_height ||
        uint64_t(vw) * uint64_t(vh) > config.max_pixels ||
        std::abs(int64_t(vx)) > config.max_width || std::abs(int64_t(vy)) > config.max_height)
      return KIRINO_LIMIT;
  }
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
    applied_fonts.clear();
  }
  renderer.Flush();
  missing_families = missing_glyphs = 0;
  if (s.state != KIRINO_CAPTION_AVAILABLE || !snapshot.document)
    return KIRINO_OK;
  const auto &caption = *snapshot.document->caption;
  size_t image_limit = std::min(config.max_image_bytes, snapshot.max_image_bytes);
  size_t region_limit = std::min(config.max_regions, snapshot.max_regions);
  size_t estimate = 0;
  for (const auto &r : caption.regions) {
    if (r.width < 0 || r.height < 0)
      return KIRINO_INVALID_DATA;
    const auto size = fitted_size(r);
    auto rw = uint64_t(std::ceil(double(size.width) * vw / caption.plane_width)) + 32;
    auto rh = uint64_t(std::ceil(double(size.height) * vh / caption.plane_height)) + 32;
    auto bytes = rw * rh * 4;
    if (bytes > image_limit || estimate > image_limit - bytes)
      return KIRINO_LIMIT;
    estimate += size_t(bytes);
  }
  // B62 background images shown at this cue add their scaled boxes to the
  // output, a PNG is first decoded at its own size and an SVG is parsed from
  // its bounded source. Font faces are loaded from their resources.
  const auto &b62 = snapshot.document->b62;
  size_t images = caption.regions.size(), transient = 0;
  auto add_transient = [&](uint64_t bytes) {
    if (bytes > image_limit || transient > image_limit - bytes)
      return false;
    transient += size_t(bytes);
    return true;
  };
  if (b62) {
    for (const auto &image : b62->value->background_images()) {
      if (!kirino::caption::b62_background_shown(image, caption.pts))
        continue;
      const auto &box = image.layout_box;
      if (box.width < 0 || box.height < 0)
        return KIRINO_INVALID_DATA;
      auto bw = uint64_t(std::ceil(double(box.width) * vw / caption.plane_width)) + 32;
      auto bh = uint64_t(std::ceil(double(box.height) * vh / caption.plane_height)) + 32;
      auto bytes = bw * bh * 4;
      if (bytes > image_limit || estimate > image_limit - bytes)
        return KIRINO_LIMIT;
      estimate += size_t(bytes);
      ++images;
      const auto &blob = *image.source.resolved;
      if (blob.kind == B62ResourceKind::kPNGImage) {
        const auto *png = blob.bytes.get();
        if (!png || png->size() < 24 || std::memcmp(png->data() + 12, "IHDR", 4))
          return KIRINO_INVALID_DATA;
        auto be32 = [&](size_t at) {
          return uint64_t(png->at(at)) << 24 | uint64_t(png->at(at + 1)) << 16 |
                 uint64_t(png->at(at + 2)) << 8 | uint64_t(png->at(at + 3));
        };
        const auto pw = be32(16), ph = be32(20);
        if (pw > 16384 || ph > 16384) // the dependency's dimension bound
          return KIRINO_INVALID_DATA;
        if (!add_transient(pw * ph * 4))
          return KIRINO_LIMIT;
      } else {
        const auto *svg = blob.bytes.get();
        if (!svg)
          return KIRINO_INVALID_DATA;
        if (svg->size() > kMaxSVGBytes || !add_transient(svg->size()))
          return KIRINO_LIMIT;
      }
    }
    for (const auto &face : b62->value->font_faces())
      for (const auto &source : face.sources) {
        const auto &blob = source.resource.resolved;
        if (!blob || !blob->bytes ||
            (blob->kind != B62ResourceKind::kWOFFFont && blob->kind != B62ResourceKind::kSVGFont))
          continue;
        // A WOFF font is decoded to its declared sfnt size (WOFF 1.0 header
        // totalSfntSize); an SVG font is parsed from its source.
        const auto &font = *blob->bytes;
        uint64_t bytes = font.size();
        if (blob->kind == B62ResourceKind::kWOFFFont) {
          if (font.size() < 20)
            continue;
          bytes += uint64_t(font[16]) << 24 | uint64_t(font[17]) << 16 | uint64_t(font[18]) << 8 |
                   uint64_t(font[19]);
        } else if (bytes > kMaxSVGBytes) {
          return KIRINO_LIMIT;
        }
        if (!add_transient(bytes))
          return KIRINO_LIMIT;
      }
    if (transient > image_limit - estimate)
      return KIRINO_LIMIT;
  }
  // The renderer copies the submitted cue but holds the shared sidecar, which
  // the store already charges once; only the cue copy and the transient
  // decode workspace are charged here.
  auto workspace = std::make_unique<kirino::caption::Charge>(
      budget, snapshot.document->reservation->documents, 0, estimate + transient);
  out.payload_reservation = std::make_unique<kirino::caption::Charge>(
      budget, 2 * images * (sizeof(KirinoCaptionRegionView) + sizeof(Image)), 0, estimate);

  struct Flush {
    Renderer &renderer;

    ~Flush() { renderer.Flush(); }
  } cleanup{renderer};

  auto fonts = std::find_if(language_fonts.begin(), language_fonts.end(),
                            [&](auto &e) { return e.first == s.language; });
  const auto &families =
      fonts != language_fonts.end() && !fonts->second.empty() ? fonts->second : common_fonts;
  if (families != applied_fonts) {
    renderer = Renderer(context);
    if (!renderer.Initialize(plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE ? CaptionType::kSuperimpose
                                                                       : CaptionType::kCaption))
      return KIRINO_UNSUPPORTED;
    if (!families.empty() && !renderer.SetDefaultFontFamily(families, true))
      return KIRINO_INVALID_DATA;
    applied_fonts = families;
  }
  if (!renderer.SetFrameSize(w, h) || !renderer.SetMargins(vy, h - vy - vh, vx, w - vx - vw))
    return KIRINO_INVALID_DATA;
  // Only the selected cue is submitted, with its document's shared sidecar
  // (ruby, font faces, backgrounds); competing cues are not appended.
  Caption cue = caption;
  for (auto &r : cue.regions) {
    const auto size = fitted_size(r);
    r.width = size.width;
    r.height = size.height;
  }
  bool appended = false;
  if (b62) {
    B62DocumentDecodeResult submission;
    submission.captions.push_back(std::move(cue));
    submission.sidecar = b62->value;
    appended = renderer.AppendB62Document(std::move(submission));
  } else {
    appended = renderer.AppendCaption(std::move(cue));
  }
  if (!appended)
    return KIRINO_INVALID_DATA;
  auto status = renderer.Render(caption.pts, out.result);
  out.view.missing_font_families = missing_families;
  out.view.missing_font_glyphs = missing_glyphs;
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
    out.regions.push_back({i.dst_x + vx, i.dst_y + vy, i.width, i.height, size_t(i.stride),
                           i.bitmap.size(), i.bitmap.data()});
  }
  out.view.regions = out.regions.data();
  out.view.region_count = out.regions.size();
  return KIRINO_OK;
}
