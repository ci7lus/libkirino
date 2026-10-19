// SPDX-License-Identifier: MPL-2.0
#include "KirinoCaptions.h"
#include "api/status_boundary.hpp"
#include <atomic>
#include <memory>
#include <mutex>

struct KirinoAppleCaptions {
  std::atomic<unsigned> references{1};
  std::mutex mutex;
  std::mutex raster_mutex;
  KirinoCaption *caption = nullptr;
  KirinoCaptionRenderer *renderer = nullptr;
  uint64_t epoch;
  KirinoCaptionConfig config{};
  KirinoAppleCaptionStats stats{};

  ~KirinoAppleCaptions() {
    kirino_caption_renderer_destroy(renderer);
    kirino_caption_destroy(caption);
  }
};

extern "C" KirinoStatus kirino_apple_captions_create(const KirinoCaptionConfig *config,
                                                     KirinoAppleCaptions **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!config)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto store = std::make_unique<KirinoAppleCaptions>();
    store->epoch = config->epoch;
    store->config = *config;
    store->config.budget = nullptr;
    auto status = kirino_caption_create(config, &store->caption);
    if (status == KIRINO_OK) {
      KirinoCaptionRenderConfig render_config{};
      render_config.max_regions = config->max_regions;
      render_config.max_image_bytes = config->max_image_bytes;
      status = kirino_caption_renderer_create(&render_config, &store->renderer);
    }
    if (status == KIRINO_OK)
      *out = store.release();
    return status;
  });
}

extern "C" KirinoStatus kirino_apple_captions_feed(KirinoAppleCaptions *store,
                                                   const KirinoPacket *packet) {
  return kirino_apple_captions_feed_at(store, packet, nullptr);
}

extern "C" KirinoStatus kirino_apple_captions_feed_at(KirinoAppleCaptions *store,
                                                      const KirinoPacket *packet,
                                                      const KirinoCaptionFeedClock *clock) {
  if (!store || !packet)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(store->mutex);
  auto status = kirino_caption_feed_at(store->caption, packet, clock);
  if (status == KIRINO_OK)
    ++store->stats.fed;
  else {
    store->stats.last_status = status;
    ++store->stats.rejected;
  }
  return status;
}

extern "C" KirinoStatus kirino_apple_captions_update_clock(KirinoAppleCaptions *s,
                                                           const KirinoCaptionFeedClock *c) {
  if (!s)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(s->mutex);
  return kirino_caption_update_clock(s->caption, c);
}

extern "C" KirinoCaptionConfig kirino_apple_captions_identity(KirinoAppleCaptions *s) {
  return s ? s->config : KirinoCaptionConfig{};
}

extern "C" KirinoStatus kirino_apple_captions_select(KirinoAppleCaptions *s,
                                                     const KirinoCaptionSelection *selection,
                                                     KirinoTime time, KirinoCaptionSnapshot **out) {
  if (!s || !out)
    return KIRINO_INVALID_DATA;
  time.epoch = s->epoch;
  std::lock_guard lock(s->mutex);
  return kirino_caption_select(s->caption, selection, time, out);
}

extern "C" KirinoStatus kirino_apple_captions_render(KirinoAppleCaptions *store, KirinoTime time,
                                                     int32_t width, int32_t height,
                                                     KirinoCaptionImage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!store)
    return KIRINO_INVALID_DATA;
  time.epoch = store->epoch;
  KirinoCaptionSnapshot *raw = nullptr;
  {
    std::lock_guard lock(store->mutex);
    auto status = kirino_caption_select(store->caption, nullptr, time, &raw);
    if (status != KIRINO_OK)
      return status;
  }
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      raw, kirino_caption_snapshot_release);
  KirinoCaptionRenderRequest request{};
  request.width = width;
  request.height = height;
  std::lock_guard raster_lock(store->raster_mutex);
  return kirino_caption_snapshot_render(store->renderer, raw, &request, out);
}

extern "C" KirinoAppleCaptionStats kirino_apple_captions_stats(KirinoAppleCaptions *store) {
  if (!store)
    return {};
  std::lock_guard lock(store->mutex);
  return store->stats;
}

extern "C" void kirino_apple_captions_retain(KirinoAppleCaptions *store) {
  if (store)
    ++store->references;
}

extern "C" void kirino_apple_captions_release(KirinoAppleCaptions *store) {
  if (store && --store->references == 0)
    delete store;
}
