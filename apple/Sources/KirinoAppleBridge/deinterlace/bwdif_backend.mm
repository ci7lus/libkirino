// SPDX-License-Identifier: MPL-2.0
#include "backend_internal.hpp"
#include "bwdif_shader.hpp"
#include "planar.hpp"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <array>
#include <deque>
#include <stdexcept>
#include <type_traits>

namespace kd {
namespace {
struct Release {
  void operator()(CFTypeRef value) const { CFRelease(value); }
};

template <typename T> using Owner = std::unique_ptr<std::remove_pointer_t<T>, Release>;
using Pixel = Owner<CVPixelBufferRef>;

struct Picture {
  Pixel pixel;
  KDFieldOrder order = KD_UNKNOWN;
  id<MTLBuffer> planes = nil;
  // A texture cache can keep the pixel buffer's allocator and its image
  // reservation alive even after a flush. Retire it with the picture.
  Owner<CVMetalTextureCacheRef> cache{};
  std::array<Owner<CVMetalTextureRef>, 2> textures{};

  id<MTLTexture> plane(id<MTLDevice> device, size_t index, MTLTextureUsage usage) {
    if (!textures[index]) {
      if (!cache) {
        CVMetalTextureCacheRef created = nullptr;
        if (CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &created) !=
            kCVReturnSuccess)
          return nil;
        cache.reset(created);
      }
      auto buffer = pixel.get();
      auto format = index == 0 ? MTLPixelFormatR8Unorm : MTLPixelFormatRG8Unorm;
      NSDictionary *options = @{(__bridge NSString *)kCVMetalTextureUsage : @(usage)};
      CVMetalTextureRef texture = nullptr;
      auto status = CVMetalTextureCacheCreateTextureFromImage(
          nullptr, cache.get(), buffer, (__bridge CFDictionaryRef)options, format,
          CVPixelBufferGetWidthOfPlane(buffer, index), CVPixelBufferGetHeightOfPlane(buffer, index),
          index, &texture);
      textures[index].reset(texture);
      if (status != kCVReturnSuccess || !texture)
        return nil;
    }
    return CVMetalTextureGetTexture(textures[index].get());
  }
};

// The pipeline is immutable. A seek discards the window, not the compiled program.
id<MTLComputePipelineState> pipeline(bool planar) {
  static id<MTLLibrary> library = []() -> id<MTLLibrary> {
    auto source = [kd::device() newLibraryWithSource:[NSString stringWithUTF8String:bwdif_source]
                                             options:nil
                                               error:nil];
    if (!source)
      throw std::runtime_error("BWDIF Metal library unavailable");
    return source;
  }();
  auto compile = [](NSString *name) -> id<MTLComputePipelineState> {
    auto function = [library newFunctionWithName:name];
    if (!function)
      throw std::runtime_error("BWDIF Metal function unavailable");
    auto compiled = [library.device newComputePipelineStateWithFunction:function error:nil];
    if (!compiled)
      throw std::runtime_error("BWDIF Metal pipeline unavailable");
    return compiled;
  };
  if (planar) {
    static auto state = compile(@"planar_field_image");
    return state;
  }
  static auto state = compile(@"field_image");
  return state;
}

class Renderer {
  id<MTLComputePipelineState> state;
  id<MTLCommandQueue> queue;
  Owner<CVPixelBufferPoolRef> pool;

public:
  explicit Renderer(CVPixelBufferRef source) {
    auto format = CVPixelBufferGetPixelFormatType(source);
    state = pipeline(planar(format));
    auto device = state.device;
    queue = [device newCommandQueue];
    if (!queue)
      throw std::runtime_error("BWDIF Metal resources unavailable");
    if (planar(format))
      format = format == kCVPixelFormatType_420YpCbCr8PlanarFullRange
                   ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                   : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *attributes = @{
      (__bridge NSString *)kCVPixelBufferWidthKey : @(CVPixelBufferGetWidth(source)),
      (__bridge NSString *)kCVPixelBufferHeightKey : @(CVPixelBufferGetHeight(source)),
      (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(format),
      (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
      (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
    };
    CVPixelBufferPoolRef buffers = nullptr;
    if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)attributes, &buffers) !=
        kCVReturnSuccess)
      throw std::bad_alloc();
    pool.reset(buffers);
  }

  // One command for both planes and both fields. Retain all four kinds of
  // texture views (previous, current, next and destination) until completion.
  bool render(Picture &before, Picture &current, Picture *after, unsigned count, Pixel &first,
              Pixel &second) {
    Picture result[2];
    for (unsigned i = 0; i < count; ++i) {
      CVPixelBufferRef pixel = nullptr;
      if (CVPixelBufferPoolCreatePixelBuffer(nullptr, pool.get(), &pixel) != kCVReturnSuccess)
        return false;
      CVBufferRemoveAllAttachments(pixel);
      result[i].pixel.reset(pixel);
    }
    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    if (!encoder)
      return false;
    [encoder setComputePipelineState:state];
    const unsigned available = (before.pixel ? 1u : 0u) | (after ? 2u : 0u);
    auto device = queue.device;
    if (current.planes) {
      [encoder setBuffer:before.planes ?: current.planes offset:0 atIndex:1];
      [encoder setBuffer:current.planes offset:0 atIndex:2];
      [encoder setBuffer:after ? after->planes : current.planes offset:0 atIndex:3];
    }
    for (unsigned p = 0; p < 2; ++p) {
      if (!current.planes) {
        auto center = current.plane(device, p, MTLTextureUsageShaderRead);
        auto previous = before.pixel ? before.plane(device, p, MTLTextureUsageShaderRead) : center;
        auto next = after ? after->plane(device, p, MTLTextureUsageShaderRead) : center;
        if (!previous || !center || !next) {
          [encoder endEncoding];
          return false;
        }
        [encoder setTexture:previous atIndex:0];
        [encoder setTexture:center atIndex:1];
        [encoder setTexture:next atIndex:2];
      }
      for (unsigned i = 0; i < count; ++i) {
        auto output = result[i].plane(device, p, MTLTextureUsageShaderWrite);
        if (!output) {
          [encoder endEncoding];
          return false;
        }
        // Progressive pictures only need a planar-to-NV12 write.
        const unsigned parity =
            current.order == KD_PROGRESSIVE ? 2 : (current.order == KD_BOTTOM_FIRST) ^ i;
        const uint32_t field[] = {parity, i, available, p + 1};
        [encoder setBytes:field length:sizeof(field) atIndex:0];
        [encoder setTexture:output atIndex:3];
        [encoder
             dispatchThreadgroups:MTLSizeMake((output.width + 15) / 16, (output.height + 7) / 8, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
      }
    }
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted)
      return false;
    first = std::move(result[0].pixel);
    second = std::move(result[1].pixel);
    return true;
  }
};

// The processor strips field attachments on outputs. Give a progressive picture
// its own metadata without copying pixels or returning the source to its pool.
Pixel share(CVPixelBufferRef input) {
  NSDictionary *attributes = @{
    (__bridge NSString *)
    kCVPixelBufferPixelFormatTypeKey : @(CVPixelBufferGetPixelFormatType(input)),
    (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
  };
  CVPixelBufferRef output = nullptr;
  auto status = CVPixelBufferCreateWithIOSurface(nullptr, CVPixelBufferGetIOSurface(input),
                                                 (__bridge CFDictionaryRef)attributes, &output);
  Pixel owned(output);
  if (status != kCVReturnSuccess || !output || input == output)
    return {};
  CVBufferSetAttachment(output, CFSTR("org.libkirino.deinterlace.source"), input,
                        kCVAttachmentMode_ShouldNotPropagate);
  return owned;
}

class BwdifBackend final : public Backend {
  const KDOutputRate rate;
  std::deque<Picture> pending;
  Picture previous;
  Pixel second;
  Owner<CFDictionaryRef> signature;
  std::unique_ptr<Renderer> renderer;
  bool draining = false;

public:
  explicit BwdifBackend(KDOutputRate rate) : rate(rate) {}

  unsigned outputs(KDFieldOrder order) const noexcept override {
    return order == KD_PROGRESSIVE || rate == KD_OUTPUT_PER_FRAME ? 1 : 2;
  }

  KDStatus send(const KDFrame &input) override {
    if (draining)
      return KD_INVALID;
    auto buffer = input.buffer;
    id<MTLBuffer> planes = nil;
    if (planar(CVPixelBufferGetPixelFormatType(buffer))) {
      planes = planar_buffer(buffer);
      const auto width = CVPixelBufferGetWidth(buffer), height = CVPixelBufferGetHeight(buffer);
      if (!planes || planes.device != kd::device() || CVPixelBufferGetPlaneCount(buffer) != 3 ||
          width > 7680 || height > 4320 || planes.length != width * height * 3 / 2)
        return KD_UNSUPPORTED;
    } else if (!CVPixelBufferGetIOSurface(buffer) || CVPixelBufferGetPlaneCount(buffer) != 2 ||
               CVPixelBufferGetWidthOfPlane(buffer, 0) != CVPixelBufferGetWidth(buffer) ||
               CVPixelBufferGetHeightOfPlane(buffer, 0) != CVPixelBufferGetHeight(buffer) ||
               CVPixelBufferGetWidthOfPlane(buffer, 1) != CVPixelBufferGetWidth(buffer) / 2 ||
               CVPixelBufferGetHeightOfPlane(buffer, 1) != CVPixelBufferGetHeight(buffer) / 2)
      return KD_UNSUPPORTED;
    Owner<CFDictionaryRef> current(copy_signature(buffer));
    if (signature) {
      // The last accepted picture is either pending or still retained for interpolation.
      auto reference = pending.empty() ? previous.pixel.get() : pending.back().pixel.get();
      if (CVPixelBufferGetPixelFormatType(buffer) != CVPixelBufferGetPixelFormatType(reference) ||
          CVPixelBufferGetWidth(buffer) != CVPixelBufferGetWidth(reference) ||
          CVPixelBufferGetHeight(buffer) != CVPixelBufferGetHeight(reference) ||
          !CFEqual(signature.get(), current.get()))
        return KD_UNSUPPORTED;
    } else {
      signature = std::move(current);
    }
    pending.push_back({Pixel(CVPixelBufferRetain(buffer)), input.order, planes});
    return KD_OK;
  }

  KDStatus receive(CVPixelBufferRef *output) override {
    if (second) {
      *output = second.release();
      return KD_OK;
    }
    if (pending.empty())
      return draining ? KD_END : KD_AGAIN;
    auto &current = pending.front();
    Pixel first;
    if (current.order == KD_PROGRESSIVE && !current.planes) {
      first = share(current.pixel.get());
      if (!first)
        return KD_FAILED;
    } else {
      if (current.order != KD_PROGRESSIVE && pending.size() == 1 && !draining)
        return KD_AGAIN;
      if (!renderer)
        renderer = std::make_unique<Renderer>(current.pixel.get());
      auto *next = pending.size() > 1 ? &pending[1] : nullptr;
      if (!renderer->render(previous, current, next, outputs(current.order), first, second))
        return KD_FAILED;
    }
    previous = std::move(current);
    pending.pop_front();
    if (draining && pending.empty())
      previous = {};
    *output = first.release();
    return KD_OK;
  }

  KDStatus drain() override {
    draining = true;
    if (pending.empty())
      previous = {};
    return KD_OK;
  }
};
} // namespace

std::unique_ptr<Backend> make_bwdif(KDOutputRate rate) {
  return std::make_unique<BwdifBackend>(rate);
}
} // namespace kd
