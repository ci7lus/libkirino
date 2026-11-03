// SPDX-License-Identifier: MPL-2.0
#include "video_backing.hpp"
#include "api/status_boundary.hpp"

@implementation KirinoVideoBacking

- (void)dealloc {
  if (pixel)
    CVPixelBufferRelease(pixel);
  kirino_frame_release(frame);
}

@end

namespace {
struct alignas(std::max_align_t) Block {
  size_t bytes;
};

void *allocate(CFIndex bytes, CFOptionFlags, void *context) {
  if (bytes <= 0)
    return nullptr;
  auto *owner = (__bridge KirinoVideoBacking *)context;
  std::lock_guard lock(owner->mutex);
  size_t count = size_t(bytes) + sizeof(Block);
  if (count < size_t(bytes) || count > kirino::apple::video_wrapper_bytes - owner->allocated)
    return nullptr;
  auto *block = static_cast<Block *>(std::malloc(count));
  if (!block)
    return nullptr;
  block->bytes = count;
  owner->allocated += count;
  return block + 1;
}

void deallocate(void *data, void *context) {
  if (!data)
    return;
  auto *owner = (__bridge KirinoVideoBacking *)context;
  std::lock_guard lock(owner->mutex);
  auto *block = static_cast<Block *>(data) - 1;
  owner->allocated -= block->bytes;
  std::free(block);
}

void *reallocate(void *data, CFIndex bytes, CFOptionFlags flags, void *context) {
  if (!data)
    return allocate(bytes, flags, context);
  if (bytes <= 0) {
    deallocate(data, context);
    return nullptr;
  }
  auto *owner = (__bridge KirinoVideoBacking *)context;
  std::lock_guard lock(owner->mutex);
  auto *block = static_cast<Block *>(data) - 1;
  size_t count = size_t(bytes) + sizeof(Block);
  if (count < size_t(bytes) ||
      count > kirino::apple::video_wrapper_bytes - owner->allocated + block->bytes)
    return nullptr;
  auto previous = block->bytes;
  auto *replacement = static_cast<Block *>(std::realloc(block, count));
  if (!replacement)
    return nullptr;
  replacement->bytes = count;
  owner->allocated = owner->allocated - previous + count;
  return replacement + 1;
}
} // namespace

KirinoStatus
kirino::apple::wrap_video_backing(CVPixelBufferRef source, const KirinoFrame *frame,
                                  std::shared_ptr<kirino::decode::VideoLease> image,
                                  const std::shared_ptr<kirino::decode::VideoBudgetState> &budget,
                                  CVPixelBufferRef *out) {
  *out = nullptr;
  auto surface = CVPixelBufferGetIOSurface(source);
  if (!surface)
    return KIRINO_UNSUPPORTED;
  KirinoVideoBacking *owner = [KirinoVideoBacking new];
  owner->frame = const_cast<KirinoFrame *>(frame);
  kirino_frame_retain(owner->frame);
  owner->pixel = CVPixelBufferRetain(source);
  owner->image = std::move(image);
  owner->budget = budget;
  auto reservation = reserve_video(budget, kirino::decode::VideoStorage::workspace,
                                   video_wrapper_bytes, 0, owner->wrapper);
  if (reservation != KIRINO_OK)
    return reservation;
  CFAllocatorContext context{0,
                             (__bridge void *)owner,
                             [](const void *p) -> const void * { return CFRetain(p); },
                             [](const void *p) { CFRelease(p); },
                             nullptr,
                             allocate,
                             reallocate,
                             deallocate,
                             nullptr};
  auto allocator = CFAllocatorCreate(kCFAllocatorDefault, &context);
  if (!allocator)
    return KIRINO_NO_MEMORY;
  NSDictionary *attributes = @{
    (__bridge NSString *)
    kCVPixelBufferPixelFormatTypeKey : @(CVPixelBufferGetPixelFormatType(source)),
    (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
  };
  auto result = CVPixelBufferCreateWithIOSurface(allocator, surface,
                                                 (__bridge CFDictionaryRef)attributes, out);
  CFRelease(allocator);
  if (result != kCVReturnSuccess)
    return KIRINO_NO_MEMORY;
  return KIRINO_OK;
}

std::shared_ptr<kirino::decode::VideoBudgetState>
kirino::apple::video_backing_budget(CVPixelBufferRef pixel) {
  CFAllocatorContext context{};
  CFAllocatorGetContext(CFGetAllocator(pixel), &context);
  if (context.allocate != allocate || context.deallocate != deallocate || !context.info)
    return {};
  return ((__bridge KirinoVideoBacking *)context.info)->budget;
}
