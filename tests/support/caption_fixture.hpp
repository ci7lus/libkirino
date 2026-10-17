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
  Bytes b{0, 0, 0, uint8_t(5 + text.size()), 0x1f, 0x20, 0, 0, uint8_t(text.size())};
  b.insert(b.end(), text.begin(), text.end());
  return group(id, b);
}

inline KirinoStatus feed(KirinoCaption *c, const Bytes &b, int64_t pts = 1000, uint64_t epoch = 0) {
  KirinoPacket p;
  p.view.codec = KIRINO_CODEC_ARIB_CAPTION;
  p.view.epoch = epoch;
  p.view.pts = {pts, 1000, epoch, true};
  p.view.payload = b.data();
  p.view.payload_size = b.size();
  return kirino_caption_feed(c, &p);
}

using Caption = std::unique_ptr<KirinoCaption, decltype(&kirino_caption_destroy)>;
using Image = std::unique_ptr<KirinoCaptionImage, decltype(&kirino_caption_image_release)>;

inline Caption create(const KirinoCaptionConfig *config = nullptr) {
  KirinoCaption *p = nullptr;
  CHECK_EQ(kirino_caption_create(config, &p), KIRINO_OK);
  CHECK(p);
  return {p, kirino_caption_destroy};
}

inline Image render(KirinoCaption *c, int64_t pts = 1000, int width = 960, int height = 540,
                    uint64_t epoch = 0) {
  KirinoCaptionImage *p = nullptr;
  CHECK_EQ(kirino_caption_render(c, {pts, 1000, epoch, true}, width, height, &p), KIRINO_OK);
  CHECK(p);
  return {p, kirino_caption_image_release};
}

inline void display(KirinoCaption *c) {
  CHECK_EQ(feed(c, management()), KIRINO_OK);
  CHECK_EQ(feed(c, statement()), KIRINO_OK);
}
} // namespace caption_fixture
