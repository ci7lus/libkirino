// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "demux/demux_internal.hpp"
#include "ts_fixture.hpp"
#include <kirino/caption.h>
#include <memory>

namespace caption_fixture {
using fixture::Bytes;

inline uint16_t crc(const uint8_t *p, size_t n) {
  uint16_t v = 0;
  while (n--) {
    v ^= uint16_t(*p++) << 8;
    for (int b = 0; b < 8; ++b)
      v = uint16_t((v << 1) ^ ((v & 0x8000) ? 0x1021 : 0));
  }
  return v;
}

inline Bytes group(uint8_t id, Bytes body, uint8_t version = 0, uint8_t link = 0,
                   uint8_t last = 0) {
  Bytes out{0x80,
            0xff,
            0xf0,
            uint8_t(id << 2 | version),
            link,
            last,
            uint8_t(body.size() >> 8),
            uint8_t(body.size())};
  out.insert(out.end(), body.begin(), body.end());
  auto sum = crc(out.data() + 3, out.size() - 3);
  out.push_back(sum >> 8);
  out.push_back(sum);
  return out;
}

inline Bytes management() { return group(0, {0, 1, 0, 'j', 'p', 'n', 0x80, 0, 0, 0}); }

inline Bytes statement(Bytes text = {0x1c, 0x44, 0x44, 0x0e, 0x81, 0x41}, uint8_t id = 1) {
  const auto size = text.size(), loop = size + 5;
  Bytes b{0,    uint8_t(loop >> 16), uint8_t(loop >> 8), uint8_t(loop), 0x1f,
          0x20, uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
  b.insert(b.end(), text.begin(), text.end());
  return group(id, b);
}

inline Bytes bitmap_statement(uint8_t id = 1) {
  Bytes drcs{1, 0x41, 0x21, 1, 0, 0, 8, 8, 255, 255, 255, 255, 255, 255, 255, 255};
  Bytes text{0x1b, 0x28, 0x20, 0x41, 0x21};
  Bytes units{0x1f, 0x30, 0, 0, uint8_t(drcs.size())};
  units.insert(units.end(), drcs.begin(), drcs.end());
  units.insert(units.end(), {0x1f, 0x20, 0, 0, uint8_t(text.size())});
  units.insert(units.end(), text.begin(), text.end());
  Bytes body{0, 0, 0, uint8_t(units.size())};
  body.insert(body.end(), units.begin(), units.end());
  return group(id, body);
}

inline Bytes image_bytes(const KirinoCaptionImage *image) {
  Bytes out;
  const auto &view = *kirino_caption_image_view(image);
  for (size_t n = 0; n < view.region_count; ++n) {
    const auto &region = view.regions[n];
    out.insert(out.end(), region.rgba, region.rgba + region.size);
  }
  return out;
}

inline KirinoStatus feed(KirinoCaption *c, const Bytes &b, int64_t pts = 1000, uint64_t epoch = 0) {
  KirinoPacket p;
  p.view.codec = KIRINO_CODEC_ARIB_CAPTION;
  p.view.epoch = epoch;
  p.view.pts = {pts, 1000, epoch, true};
  p.view.payload = b.data();
  p.view.payload_size = b.size();
  return kirino_caption_feed_at(c, &p, nullptr);
}

using Caption = std::unique_ptr<KirinoCaption, decltype(&kirino_caption_destroy)>;
using Image = std::unique_ptr<KirinoCaptionImage, decltype(&kirino_caption_image_release)>;

inline Caption create(const KirinoCaptionConfig *config = nullptr) {
  KirinoCaptionConfig defaults{};
  defaults.format = KIRINO_CAPTION_FORMAT_B24;
  defaults.profile = KIRINO_CAPTION_PROFILE_A;
  KirinoCaption *p = nullptr;
  CHECK_EQ(kirino_caption_create(config ? config : &defaults, &p), KIRINO_OK);
  CHECK(p);
  return {p, kirino_caption_destroy};
}

inline KirinoStatus raster_at(KirinoCaption *c, KirinoTime at, int width, int height,
                              KirinoCaptionImage **out) {
  *out = nullptr;
  KirinoCaptionSnapshot *s = nullptr;
  auto status = kirino_caption_select(c, nullptr, at, &s);
  if (status != KIRINO_OK)
    return status;
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      s, kirino_caption_snapshot_release);
  KirinoCaptionRenderer *r = nullptr;
  status = kirino_caption_renderer_create(nullptr, &r);
  if (status != KIRINO_OK)
    return status;
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
      r, kirino_caption_renderer_destroy);
  KirinoCaptionRenderRequest request{};
  request.width = width;
  request.height = height;
  return kirino_caption_snapshot_render(r, s, &request, out);
}

inline Image render(KirinoCaption *c, int64_t pts = 1000, int width = 960, int height = 540,
                    uint64_t epoch = 0) {
  KirinoCaptionImage *p = nullptr;
  CHECK_EQ(raster_at(c, {pts, 1000, epoch, true}, width, height, &p), KIRINO_OK);
  CHECK(p);
  return {p, kirino_caption_image_release};
}

inline void display(KirinoCaption *c) {
  CHECK_EQ(feed(c, management()), KIRINO_OK);
  CHECK_EQ(feed(c, statement()), KIRINO_OK);
}
} // namespace caption_fixture
