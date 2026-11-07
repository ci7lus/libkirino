// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "caption/caption_internal.hpp"
using kirino::api::boundary;
extern "C" {
KirinoStatus kirino_caption_create(const KirinoCaptionConfig *config, KirinoCaption **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!config ||
      (config->format != KIRINO_CAPTION_FORMAT_B24 &&
       config->format != KIRINO_CAPTION_FORMAT_B62) ||
      config->plane < KIRINO_CAPTION_PLANE_UNKNOWN ||
      config->plane > KIRINO_CAPTION_PLANE_SUPERIMPOSE ||
      (config->has_caption_timing && config->caption_timing > 2) ||
      (config->observation.acquisition_epoch &&
       config->observation.source.value != config->source.value) ||
      (config->component.value &&
       (!config->source.value || config->component.source.value != config->source.value)))
    return KIRINO_INVALID_DATA;
  if (config->format == KIRINO_CAPTION_FORMAT_B62 &&
      config->profile != KIRINO_CAPTION_PROFILE_UNKNOWN)
    return KIRINO_INVALID_DATA;
  if (config->format == KIRINO_CAPTION_FORMAT_B24 &&
      ((config->profile != KIRINO_CAPTION_PROFILE_A &&
        config->profile != KIRINO_CAPTION_PROFILE_C) ||
       (config->profile == KIRINO_CAPTION_PROFILE_C &&
        config->plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE)))
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto c = std::make_unique<KirinoCaption>(*config);
    auto status = c->initialize();
    if (status == KIRINO_OK)
      *out = c.release();
    return status;
  });
}

KirinoStatus kirino_caption_feed_at(KirinoCaption *c, const KirinoPacket *p,
                                    const KirinoCaptionFeedClock *clock) {
  auto *v = kirino_packet_view(p);
  if (!c || !v)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return c->feed(*p, clock); },
                  [c](KirinoStatus) noexcept {
                    for (auto &decoder : c->decoders)
                      decoder.reset();
                    if (c->b62)
                      c->b62->Reset();
                    c->state.assembly.discard();
                  });
}

KirinoStatus kirino_caption_select(KirinoCaption *c, const KirinoCaptionSelection *selection,
                                   KirinoTime time, KirinoCaptionSnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!c || (selection && selection->has_language_tag && selection->language_tag > 7))
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto s = std::make_unique<KirinoCaptionSnapshot>();
    auto status = c->select(selection ? *selection : KirinoCaptionSelection{}, time, *s);
    if (status == KIRINO_OK)
      *out = s.release();
    return status;
  });
}

KirinoStatus kirino_caption_content_cursor(KirinoCaption *c,
                                           const KirinoCaptionSelection *selection, KirinoTime time,
                                           KirinoCaptionContentCursor *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!c || (selection && selection->has_language_tag && selection->language_tag > 7))
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    KirinoCaptionSnapshot snapshot;
    auto status = c->select(selection ? *selection : KirinoCaptionSelection{}, time, snapshot,
                            false, &out->next_change);
    if (status == KIRINO_OK) {
      out->revision = c->content_revision;
      out->document_serial = snapshot.view.document_serial;
      out->state = snapshot.view.state;
    }
    return status;
  });
}

KirinoStatus kirino_caption_advance(KirinoCaption *c, KirinoTime time) {
  if (!c)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return c->advance(time); });
}

KirinoStatus kirino_caption_update_clock(KirinoCaption *c, const KirinoCaptionFeedClock *clock) {
  if (!c || !clock)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return c->update_clock(clock); });
}

const KirinoCaptionSnapshotView *kirino_caption_snapshot_view(const KirinoCaptionSnapshot *s) {
  return s ? &s->view : nullptr;
}

void kirino_caption_snapshot_retain(KirinoCaptionSnapshot *s) {
  if (s)
    s->references.fetch_add(1, std::memory_order_relaxed);
}

void kirino_caption_snapshot_release(KirinoCaptionSnapshot *s) {
  if (s && s->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete s;
}

KirinoStatus kirino_caption_renderer_create(const KirinoCaptionRenderConfig *config,
                                            KirinoCaptionRenderer **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return boundary([&] {
    auto c = config ? *config : KirinoCaptionRenderConfig{};
    if (c.max_width < 0 || c.max_height < 0)
      return KIRINO_INVALID_DATA;
    // A BS8K caption renders at 7680 x 4320; its region images may need four times
    // the 64 MiB a 4K raster was given.
    if (!c.max_width)
      c.max_width = 8192;
    if (!c.max_height)
      c.max_height = 8192;
    if (!c.max_pixels)
      c.max_pixels = 8192 * 4320;
    if (!c.max_image_bytes)
      c.max_image_bytes = 256 * 1024 * 1024;
    if (!c.max_regions)
      c.max_regions = 64;
    auto r = std::make_unique<KirinoCaptionRenderer>(c);
    if (!r->renderer.Initialize())
      return KIRINO_UNSUPPORTED;
    auto status = r->set_fonts(c.fonts);
    if (status != KIRINO_OK)
      return status;
    *out = r.release();
    return KIRINO_OK;
  });
}

void kirino_caption_renderer_destroy(KirinoCaptionRenderer *r) { delete r; }

KirinoStatus kirino_caption_renderer_set_fonts(KirinoCaptionRenderer *r,
                                               const KirinoCaptionFonts *fonts) {
  if (!r)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return r->set_fonts(fonts ? *fonts : KirinoCaptionFonts{}); });
}

KirinoStatus kirino_caption_snapshot_render(KirinoCaptionRenderer *r,
                                            const KirinoCaptionSnapshot *s,
                                            const KirinoCaptionRenderRequest *request,
                                            KirinoCaptionImage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!r || !s || !request)
    return KIRINO_INVALID_DATA;
  return boundary(
      [&] {
        auto image = std::make_unique<KirinoCaptionImage>();
        auto status = r->render(*s, *request, *image);
        if (status == KIRINO_OK)
          *out = image.release();
        return status;
      },
      [r](KirinoStatus) noexcept { r->renderer.Flush(); });
}

void kirino_caption_reset(KirinoCaption *c, uint64_t epoch) {
  if (c)
    c->reset(epoch);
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
