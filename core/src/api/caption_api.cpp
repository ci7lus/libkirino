// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "caption/caption_internal.hpp"
using kirino::api::boundary;
extern "C" {
KirinoStatus kirino_caption_create(const KirinoCaptionConfig *config, KirinoCaption **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (config && config->language_tag > 8)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto c = std::make_unique<KirinoCaption>(config ? *config : KirinoCaptionConfig{});
    auto s = c->initialize();
    if (s == KIRINO_OK)
      *out = c.release();
    return s;
  });
}

KirinoStatus kirino_caption_feed(KirinoCaption *c, const KirinoPacket *p) {
  auto *v = kirino_packet_view(p);
  if (!c || !v)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return c->feed(*v); },
                  [c](KirinoStatus) noexcept {
                    c->decoder.reset();
                    c->state.assembly.discard();
                  });
}

KirinoStatus kirino_caption_render(KirinoCaption *c, KirinoTime t, int32_t w, int32_t h,
                                   KirinoCaptionImage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!c)
    return KIRINO_INVALID_DATA;
  return boundary(
      [&] {
        auto image = std::make_unique<KirinoCaptionImage>();
        auto s = c->render(t, w, h, *image);
        if (s == KIRINO_OK)
          *out = image.release();
        return s;
      },
      [c](KirinoStatus) noexcept { c->rendered_serial = 0; });
}

void kirino_caption_reset(KirinoCaption *c, uint64_t e) {
  if (c)
    c->reset(e);
}

void kirino_caption_destroy(KirinoCaption *c) { delete c; }

const KirinoCaptionImageView *kirino_caption_image_view(const KirinoCaptionImage *i) {
  return i ? &i->view : nullptr;
}

void kirino_caption_image_retain(KirinoCaptionImage *i) {
  if (i)
    i->references.fetch_add(1, std::memory_order_relaxed);
}

void kirino_caption_image_release(KirinoCaptionImage *i) {
  if (i && i->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete i;
}
}
