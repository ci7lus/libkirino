// SPDX-License-Identifier: MPL-2.0
#include "KirinoCaptions.h"
#include "api/status_boundary.hpp"
#include <atomic>
#include <memory>
#include <mutex>

struct KirinoAppleCaptions {
  std::atomic<unsigned> references{1};
  std::mutex mutex;
  KirinoCaption *caption = nullptr;
  uint64_t epoch;
  KirinoAppleCaptionStats stats{};

  ~KirinoAppleCaptions() { kirino_caption_destroy(caption); }
};

extern "C" KirinoStatus kirino_apple_captions_create(uint64_t epoch, KirinoAppleCaptions **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    auto store = std::make_unique<KirinoAppleCaptions>();
    store->epoch = epoch;
    KirinoCaptionConfig config{};
    config.epoch = epoch;
    config.max_input_bytes = 256 * 1024;
    config.max_retained_bytes = 4 * 1024 * 1024;
    config.max_captions = 128;
    config.max_image_bytes = 8 * 1024 * 1024;
    config.max_regions = 128;
    auto status = kirino_caption_create(&config, &store->caption);
    if (status == KIRINO_OK)
      *out = store.release();
    return status;
  });
}

extern "C" KirinoStatus kirino_apple_captions_feed(KirinoAppleCaptions *store,
                                                   const KirinoPacket *packet) {
  if (!store || !packet)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(store->mutex);
  auto status = kirino_caption_feed(store->caption, packet);
  if (status == KIRINO_OK)
    ++store->stats.fed;
  else {
    store->stats.last_status = status;
    ++store->stats.rejected;
  }
  return status;
}

extern "C" KirinoStatus kirino_apple_captions_render(KirinoAppleCaptions *store, KirinoTime time,
                                                     int32_t width, int32_t height,
                                                     KirinoCaptionImage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!store)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(store->mutex);
  time.epoch = store->epoch;
  return kirino_caption_render(store->caption, time, width, height, out);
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
