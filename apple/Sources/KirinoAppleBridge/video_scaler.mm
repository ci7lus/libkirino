// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "video_scale_internal.hpp"
#include "video_scaler_shader.hpp"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <simd/simd.h>

namespace {
template <class T> struct ScaleCF {
  T value = nullptr;

  ~ScaleCF() {
    if (value)
      CFRelease(value);
  }
};

struct ScaleBudgetState {
  std::mutex mutex;
  size_t max_frames, max_live, max_cache;
  KirinoAppleVideoScaleUsage usage{};
};
} // namespace

@interface KirinoVideoScaleLease : NSObject {
@public
  std::shared_ptr<ScaleBudgetState> state;
  size_t bytes;
  bool cache;
}
@end
@implementation KirinoVideoScaleLease

- (void)dealloc {
  if (!state)
    return;
  std::lock_guard lock(state->mutex);
  if (cache)
    state->usage.cache_bytes -= bytes;
  else {
    state->usage.live_bytes -= bytes;
    --state->usage.live_frames;
  }
}

@end

namespace {
KirinoStatus reserve(const std::shared_ptr<ScaleBudgetState> &state, size_t count, bool cache,
                     KirinoVideoScaleLease **out) {
  std::lock_guard lock(state->mutex);
  size_t limit = cache ? state->max_cache : state->max_live;
  auto &used = cache ? state->usage.cache_bytes : state->usage.live_bytes;
  if (count > limit)
    return KIRINO_LIMIT;
  if (used > limit - count || (!cache && state->usage.live_frames >= state->max_frames))
    return KIRINO_AGAIN;
  KirinoVideoScaleLease *lease = [KirinoVideoScaleLease new];
  if (!lease)
    return KIRINO_NO_MEMORY;
  lease->bytes = count;
  lease->cache = cache;
  used += count;
  if (!cache)
    ++state->usage.live_frames;
  state->usage.peak_bytes =
      std::max(state->usage.peak_bytes, state->usage.live_bytes + state->usage.cache_bytes);
  lease->state = state;
  *out = lease;
  return KIRINO_OK;
}

void adjust(KirinoVideoScaleLease *lease, size_t count) {
  std::lock_guard lock(lease->state->mutex);
  lease->state->usage.live_bytes -= lease->bytes - count;
  lease->bytes = count;
}

bool chroma_phase(CVPixelBufferRef pixel, simd_float2 &phase) {
  auto top = CVBufferGetAttachment(pixel, kCVImageBufferChromaLocationTopFieldKey, nullptr);
  auto bottom = CVBufferGetAttachment(pixel, kCVImageBufferChromaLocationBottomFieldKey, nullptr);
  if (!top || (bottom && !CFEqual(top, bottom)))
    return false;

  const struct {
    CFStringRef key;
    float x, y;
  } positions[] = {{kCVImageBufferChromaLocation_Left, 0, .5},
                   {kCVImageBufferChromaLocation_Center, .5, .5},
                   {kCVImageBufferChromaLocation_TopLeft, 0, 0},
                   {kCVImageBufferChromaLocation_Top, .5, 0},
                   {kCVImageBufferChromaLocation_BottomLeft, 0, 1},
                   {kCVImageBufferChromaLocation_Bottom, .5, 1}};

  for (auto p : positions)
    if (CFEqual(top, p.key)) {
      phase = {p.x, p.y};
      return true;
    }
  return false;
}

void attach_origin(CMSampleBufferRef source, CVPixelBufferRef destination) {
  auto pixel = CMSampleBufferGetImageBuffer(source);
  if (CVBufferGetAttachment(pixel, kirino::apple::video_origin_key, nullptr))
    return;
  kirino::apple::VideoOriginRecord record;
  std::memset(&record, 0, sizeof(record));
  record.version = 1;
  auto &v = record.source.video;
  v.width = int32_t(CVPixelBufferGetWidth(pixel));
  v.height = int32_t(CVPixelBufferGetHeight(pixel));
  v.dimensions_evidence = KIRINO_EVIDENCE_DECODED;
  NSDictionary *sar = (__bridge NSDictionary *)CVBufferGetAttachment(
      pixel, kCVImageBufferPixelAspectRatioKey, nullptr);
  if (sar) {
    v.sar_num =
        [sar[(__bridge NSString *)kCVImageBufferPixelAspectRatioHorizontalSpacingKey] intValue];
    v.sar_den =
        [sar[(__bridge NSString *)kCVImageBufferPixelAspectRatioVerticalSpacingKey] intValue];
    v.sar_evidence = KIRINO_EVIDENCE_DECODED;
  }
  auto code = [&](CFStringRef key, auto convert) -> int32_t {
    auto text = CVBufferGetAttachment(pixel, key, nullptr);
    return text && CFGetTypeID(text) == CFStringGetTypeID()
               ? convert(static_cast<CFStringRef>(text))
               : 0;
  };
  v.color_primaries =
      code(kCVImageBufferColorPrimariesKey, CVColorPrimariesGetIntegerCodePointForString);
  v.transfer_characteristics =
      code(kCVImageBufferTransferFunctionKey, CVTransferFunctionGetIntegerCodePointForString);
  v.matrix_coefficients =
      code(kCVImageBufferYCbCrMatrixKey, CVYCbCrMatrixGetIntegerCodePointForString);
  auto type = CVPixelBufferGetPixelFormatType(pixel);
  v.color_range = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                          type == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                      ? 2
                      : 1;
  v.color_evidence = v.color_primaries && v.transfer_characteristics && v.matrix_coefficients
                         ? KIRINO_EVIDENCE_DECODED
                         : KIRINO_EVIDENCE_UNKNOWN;
  record.source.clean_aperture =
      CMVideoFormatDescriptionGetCleanAperture(CMSampleBufferGetFormatDescription(source), true);
  NSData *data = [NSData dataWithBytes:&record length:sizeof(record)];
  CVBufferSetAttachment(destination, kirino::apple::video_origin_key, (__bridge CFDataRef)data,
                        kCVAttachmentMode_ShouldPropagate);
}
} // namespace

struct KirinoAppleVideoScaleBudget {
  std::atomic<unsigned> references{1};
  std::shared_ptr<ScaleBudgetState> state;
};

struct KirinoAppleVideoScaler {
  uint32_t minimum;
  size_t max_bytes;
  std::shared_ptr<ScaleBudgetState> budget;

  struct Key {
    int width, height;
    OSType format;
    bool operator==(const Key &) const = default;
  };

  std::optional<Key> key;
  CVPixelBufferPoolRef pool = nullptr;
  KirinoVideoScaleLease *cache_lease = nil;
  id<MTLDevice> device = nil;
  id<MTLCommandQueue> queue = nil;
  id<MTLComputePipelineState> pipeline = nil;
  CVMetalTextureCacheRef texture_cache = nullptr;

  ~KirinoAppleVideoScaler() {
    reset();
    if (texture_cache)
      CFRelease(texture_cache);
  }

  void reset() {
    if (pool) {
      CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers);
      CFRelease(pool);
      pool = nullptr;
    }
    key.reset();
    cache_lease = nil;
  }

  KirinoStatus initialize_gpu() {
    if (pipeline)
      return KIRINO_OK;
    device = MTLCreateSystemDefaultDevice();
    if (!device)
      return KIRINO_UNSUPPORTED;
    queue = [device newCommandQueue];
    NSError *error = nil;
    auto library = [device newLibraryWithSource:@(kirino_video_scale_shader)
                                        options:nil
                                          error:&error];
    auto function = [library newFunctionWithName:@"scale_yuv"];
    pipeline = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
    if (!queue || !pipeline)
      return KIRINO_IO_ERROR;
    if (CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &texture_cache) !=
        kCVReturnSuccess)
      return KIRINO_UNSUPPORTED;
    return KIRINO_OK;
  }

  KirinoStatus acquire(Key requested, CVPixelBufferRef *out) {
    NSDictionary *attributes = @{
      (__bridge NSString *)kCVPixelBufferWidthKey : @(requested.width),
      (__bridge NSString *)kCVPixelBufferHeightKey : @(requested.height),
      (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(requested.format),
      (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
      (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
    };
    if (!key || *key != requested) {
      reset();
      KirinoVideoScaleLease *cache = nil;
      auto status = reserve(budget, max_bytes * 2, true, &cache);
      if (status != KIRINO_OK)
        return status;
      if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)attributes, &pool) !=
          kCVReturnSuccess)
        return KIRINO_NO_MEMORY;
      cache_lease = cache;
      key = requested;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
      ScaleCF<CVPixelBufferRef> pixel;
      NSDictionary *aux = @{(__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @2};
      auto cv = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
          nullptr, pool, (__bridge CFDictionaryRef)aux, &pixel.value);
      bool standalone = cv == kCVReturnWouldExceedAllocationThreshold;
      if (!standalone && cv != kCVReturnSuccess)
        return KIRINO_NO_MEMORY;
      if (pixel.value)
        CVBufferRemoveAttachment(pixel.value, CFSTR("org.libkirino.private.video-scale-lease"));
      KirinoVideoScaleLease *lease = nil;
      auto status = reserve(budget, max_bytes, false, &lease);
      if (status != KIRINO_OK) {
        if (!attempt && status == KIRINO_AGAIN) {
          if (pixel.value) {
            CFRelease(pixel.value);
            pixel.value = nullptr;
          }
          CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers);
          continue;
        }
        return status;
      }
      if (standalone && CVPixelBufferCreate(nullptr, requested.width, requested.height,
                                            requested.format, (__bridge CFDictionaryRef)attributes,
                                            &pixel.value) != kCVReturnSuccess)
        return KIRINO_NO_MEMORY;
      auto bytes = CVPixelBufferGetDataSize(pixel.value);
      if (!bytes || bytes > max_bytes)
        return KIRINO_LIMIT;
      adjust(lease, bytes);
      CVBufferSetAttachment(pixel.value, CFSTR("org.libkirino.private.video-scale-lease"),
                            (__bridge CFTypeRef)lease, kCVAttachmentMode_ShouldNotPropagate);
      *out = pixel.value;
      pixel.value = nullptr;
      return KIRINO_OK;
    }
    return KIRINO_AGAIN;
  }
};

extern "C" KirinoStatus kirino_apple_video_scale_budget_create(size_t frames, size_t live,
                                                               size_t cache,
                                                               KirinoAppleVideoScaleBudget **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!frames || !live || !cache || live > SIZE_MAX - cache)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto b = std::make_unique<KirinoAppleVideoScaleBudget>();
    b->state = std::make_shared<ScaleBudgetState>();
    b->state->max_frames = frames;
    b->state->max_live = live;
    b->state->max_cache = cache;
    *out = b.release();
    return KIRINO_OK;
  });
}

extern "C" void kirino_apple_video_scale_budget_retain(KirinoAppleVideoScaleBudget *b) {
  if (b)
    ++b->references;
}

extern "C" void kirino_apple_video_scale_budget_release(KirinoAppleVideoScaleBudget *b) {
  if (b && --b->references == 0)
    delete b;
}

extern "C" void kirino_apple_video_scale_budget_usage(const KirinoAppleVideoScaleBudget *b,
                                                      KirinoAppleVideoScaleUsage *out) {
  if (!out)
    return;
  *out = {};
  if (b) {
    std::lock_guard lock(b->state->mutex);
    *out = b->state->usage;
  }
}

extern "C" KirinoStatus kirino_apple_video_scaler_create(uint32_t height, size_t max_bytes,
                                                         KirinoAppleVideoScaleBudget *b,
                                                         KirinoAppleVideoScaler **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (height > 2160 || !max_bytes || max_bytes > SIZE_MAX / 2 || !b)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto s = std::make_unique<KirinoAppleVideoScaler>();
    s->minimum = height;
    s->max_bytes = max_bytes;
    s->budget = b->state;
    *out = s.release();
    return KIRINO_OK;
  });
}

extern "C" void kirino_apple_video_scaler_reset(KirinoAppleVideoScaler *s) {
  if (s)
    s->reset();
}

extern "C" void kirino_apple_video_scaler_destroy(KirinoAppleVideoScaler *s) { delete s; }

extern "C" KirinoStatus kirino_apple_video_scaler_copy(KirinoAppleVideoScaler *s,
                                                       CMSampleBufferRef source,
                                                       CMSampleBufferRef *out, size_t *bytes,
                                                       KirinoAppleFailureDetail *failure) {
  if (failure)
    *failure = {};
  if (!out || !bytes)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  *bytes = 0;
  if (!s)
    return KIRINO_INVALID_DATA;
  auto result = kirino::api::boundary([&] {
    @autoreleasepool {
      KirinoAppleVideoScaleLayout layout{};
      auto status = kirino_apple_video_scale_layout(source, s->minimum, &layout);
      if (status != KIRINO_OK)
        return status;
      auto input = CMSampleBufferGetImageBuffer(source);
      if (!layout.required) {
        s->reset();
        CFRetain(source);
        *out = source;
        *bytes = CVPixelBufferGetDataSize(input);
        return KIRINO_OK;
      }
      auto format = CVPixelBufferGetPixelFormatType(input);
      bool ten = format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                 format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
      simd_float2 phase;
      if ((!ten && format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
           format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
          CVPixelBufferGetPlaneCount(input) != 2 || !chroma_phase(input, phase))
        return KIRINO_UNSUPPORTED;
      status = s->initialize_gpu();
      if (status != KIRINO_OK)
        return status;
      ScaleCF<CVPixelBufferRef> output;
      status = s->acquire({layout.width, layout.height, format}, &output.value);
      if (status != KIRINO_OK)
        return status;
      CVBufferPropagateAttachments(input, output.value);
      attach_origin(source, output.value);
      CVBufferSetAttachment(
          output.value, kCVImageBufferPixelAspectRatioKey, (__bridge CFDictionaryRef) @{
            (__bridge NSString *)kCVImageBufferPixelAspectRatioHorizontalSpacingKey : @1,
            (__bridge NSString *)kCVImageBufferPixelAspectRatioVerticalSpacingKey : @1
          },
          kCVAttachmentMode_ShouldPropagate);
      auto a = layout.clean_aperture;
      CVBufferSetAttachment(
          output.value, kCVImageBufferCleanApertureKey, (__bridge CFDictionaryRef) @{
            (__bridge NSString *)kCVImageBufferCleanApertureWidthKey : @(a.size.width),
            (__bridge NSString *)kCVImageBufferCleanApertureHeightKey : @(a.size.height),
            (__bridge NSString *)kCVImageBufferCleanApertureHorizontalOffsetKey :
                @(CGRectGetMidX(a) - layout.width / 2.),
            (__bridge NSString *)
            kCVImageBufferCleanApertureVerticalOffsetKey : @(CGRectGetMidY(a) - layout.height / 2.)
          },
          kCVAttachmentMode_ShouldPropagate);
      for (auto key :
           {kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocationBottomFieldKey})
        CVBufferSetAttachment(output.value, key, kCVImageBufferChromaLocation_Center,
                              kCVAttachmentMode_ShouldPropagate);
      auto command = [s->queue commandBuffer];
      if (!command)
        return KIRINO_IO_ERROR;
      ScaleCF<CVMetalTextureRef> textures[4];
      struct Parameters {
        simd_float2 input_size, output_size, phase;
        float packing, maximum;
        uint32_t chroma;
      };
      for (size_t plane = 0; plane < 2; ++plane) {
        auto type = plane ? (ten ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm)
                          : (ten ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm);
        id<MTLTexture> metal[2];
        for (size_t index = 0; index < 2; ++index) {
          auto pixel = index ? output.value : input;
          auto cv = CVMetalTextureCacheCreateTextureFromImage(
              nullptr, s->texture_cache, pixel, nullptr, type,
              CVPixelBufferGetWidthOfPlane(pixel, plane),
              CVPixelBufferGetHeightOfPlane(pixel, plane), plane,
              &textures[plane * 2 + index].value);
          if (cv != kCVReturnSuccess ||
              !(metal[index] = CVMetalTextureGetTexture(textures[plane * 2 + index].value)))
            return KIRINO_UNSUPPORTED;
        }
        auto encoder = [command computeCommandEncoder];
        if (!encoder)
          return KIRINO_IO_ERROR;
        [encoder setComputePipelineState:s->pipeline];
        [encoder setTexture:metal[0] atIndex:0];
        [encoder setTexture:metal[1] atIndex:1];
        Parameters p{{float(CVPixelBufferGetWidth(input)), float(CVPixelBufferGetHeight(input))},
                     {float(layout.width), float(layout.height)},
                     phase,
                     ten ? 65535.f / 64 : 255.f,
                     ten ? 1023.f : 255.f,
                     uint32_t(plane)};
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        NSUInteger width = s->pipeline.threadExecutionWidth;
        [encoder dispatchThreads:MTLSizeMake(metal[1].width, metal[1].height, 1)
            threadsPerThreadgroup:MTLSizeMake(
                                      width,
                                      std::max<NSUInteger>(
                                          1, s->pipeline.maxTotalThreadsPerThreadgroup / width),
                                      1)];
        [encoder endEncoding];
      }
      [command commit];
      [command waitUntilCompleted];
      if (command.status != MTLCommandBufferStatusCompleted)
        return KIRINO_IO_ERROR;
      ScaleCF<CMVideoFormatDescriptionRef> description;
      if (CMVideoFormatDescriptionCreateForImageBuffer(nullptr, output.value, &description.value) !=
          noErr)
        return KIRINO_IO_ERROR;
      CMSampleTimingInfo timing{CMSampleBufferGetDuration(source),
                                CMSampleBufferGetPresentationTimeStamp(source),
                                CMSampleBufferGetDecodeTimeStamp(source)};
      if (CMSampleBufferCreateReadyWithImageBuffer(nullptr, output.value, description.value,
                                                   &timing, out) != noErr)
        return KIRINO_IO_ERROR;
      *bytes = CVPixelBufferGetDataSize(output.value);
      return KIRINO_OK;
    }
  });
  if (failure && result != KIRINO_OK && result != KIRINO_AGAIN) {
    failure->operation = KIRINO_APPLE_FAILURE_FRAME_CONVERSION;
    failure->primary_status = result;
  }
  return result;
}
