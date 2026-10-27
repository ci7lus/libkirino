// SPDX-License-Identifier: MPL-2.0
#include "KirinoCaptions.h"
#include "api/status_boundary.hpp"
#import <Foundation/Foundation.h>
#include <atomic>
#include <memory>
#include <mutex>
@interface KCaptionRegionData : NSData {
  KirinoCaptionImage *_image;
  size_t _index;
}
- (instancetype)initWithImage:(KirinoCaptionImage *)image index:(size_t)index;
@end
@implementation KCaptionRegionData

- (instancetype)initWithImage:(KirinoCaptionImage *)image index:(size_t)index {
  self = [super init];
  if (self) {
    _image = image;
    _index = index;
    kirino_caption_image_retain(image);
  }
  return self;
}

- (const void *)bytes {
  return kirino_caption_image_view(_image)->regions[_index].rgba;
}

- (NSUInteger)length {
  return kirino_caption_image_view(_image)->regions[_index].size;
}

- (id)copyWithZone:(NSZone *)zone {
  return self;
}

- (void)dealloc {
  kirino_caption_image_release(_image);
}

@end

extern "C" CGImageRef kirino_apple_caption_copy_region_image(KirinoCaptionImage *image,
                                                             size_t index) {
  const auto *view = kirino_caption_image_view(image);
  if (!view || index >= view->region_count)
    return nullptr;
  const auto &r = view->regions[index];
  if (!r.rgba || r.width <= 0 || r.height <= 0 || r.stride < size_t(r.width) * 4 ||
      uint64_t(r.stride) * uint64_t(r.height) > r.size)
    return nullptr;
  @autoreleasepool {
    KCaptionRegionData *data = [[KCaptionRegionData alloc] initWithImage:image index:index];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGImageRef result = provider && space ? CGImageCreate(r.width, r.height, 8, 32, r.stride, space,
                                                          kCGImageAlphaPremultipliedLast, provider,
                                                          nullptr, true, kCGRenderingIntentDefault)
                                          : nullptr;
    if (space)
      CGColorSpaceRelease(space);
    if (provider)
      CGDataProviderRelease(provider);
    return result;
  }
}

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
  ++s->stats.selections;
  return kirino_caption_select(s->caption, selection, time, out);
}

extern "C" KirinoStatus
kirino_apple_captions_content_cursor(KirinoAppleCaptions *s,
                                     const KirinoCaptionSelection *selection, KirinoTime time,
                                     KirinoCaptionContentCursor *out) {
  if (!s)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(s->mutex);
  return kirino_caption_content_cursor(s->caption, selection, time, out);
}

extern "C" KirinoStatus kirino_apple_captions_advance(KirinoAppleCaptions *store, KirinoTime time) {
  if (!store)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(store->mutex);
  return kirino_caption_advance(store->caption, time);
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
  if (!store->renderer) {
    KirinoCaptionRenderConfig config{};
    config.max_regions = store->config.max_regions;
    config.max_image_bytes = store->config.max_image_bytes;
    auto status = kirino_caption_renderer_create(&config, &store->renderer);
    if (status != KIRINO_OK)
      return status;
  }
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
