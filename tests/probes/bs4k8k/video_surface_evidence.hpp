// SPDX-License-Identifier: MPL-2.0
#pragma once
// SPDX-License-Identifier: MPL-2.0
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <vector>

static void report(NSDictionary *value) {
  NSData *data =
      [NSJSONSerialization dataWithJSONObject:value options:NSJSONWritingSortedKeys error:nil];
  puts([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding].UTF8String);
  fflush(stdout);
}

struct DecodeEvidence {
  size_t width;
  size_t height;
  int depth, transfer;
  size_t received = 0;
  size_t valid = 0;
  size_t gpu = 0;
  std::vector<CMSampleBufferRef> presentation;
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  CVMetalTextureCacheRef cache = nullptr;

  DecodeEvidence(size_t w, size_t h, int d = 10, int t = 18)
      : width(w), height(h), depth(d), transfer(t) {
    if (device)
      CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr, &cache);
  }

  ~DecodeEvidence() {
    for (auto sample : presentation)
      CFRelease(sample);
    if (cache)
      CFRelease(cache);
  }
};

static bool attachment(CVPixelBufferRef buffer, CFStringRef key, CFStringRef expected) {
  CFTypeRef value = CVBufferCopyAttachment(buffer, key, nullptr);
  bool matches = value && CFEqual(value, expected);
  if (value)
    CFRelease(value);
  return matches;
}

static void decoded(void *opaque, void *, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime pts, CMTime duration) {
  auto &state = *static_cast<DecodeEvidence *>(opaque);
  ++state.received;
  if (status || !image) {
    report(@{
      @"stage" : @"decoded",
      @"status" : @(status),
      @"image" : @(image != nullptr),
      @"flags" : @(flags)
    });
    return;
  }
  const auto format = CVPixelBufferGetPixelFormatType(image);
  const auto width = CVPixelBufferGetWidth(image);
  const auto height = CVPixelBufferGetHeight(image);
  const auto planes = CVPixelBufferGetPlaneCount(image);
  bool primaries =
      attachment(image, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020);
  auto expected_transfer = state.transfer == 18   ? kCVImageBufferTransferFunction_ITU_R_2100_HLG
                           : state.transfer == 16 ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
                                                  : kCVImageBufferTransferFunction_ITU_R_709_2;
  bool transfer = attachment(image, kCVImageBufferTransferFunctionKey, expected_transfer);
  bool matrix =
      attachment(image, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020);
  bool chroma =
      attachment(image, kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_Left);
  auto surface = CVPixelBufferGetIOSurface(image);
  bool storage = format == (state.depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                              : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) &&
                 width == state.width && height == state.height && planes == 2 && surface;
  bool metadata = storage && width == state.width && height == state.height && planes == 2 &&
                  primaries && transfer && matrix && chroma && surface;
  bool textureValid = false;
  bool readbackValid = false;
  uint64_t checksum = 0;
  CVMetalTextureRef textures[2] = {};
  if (storage && state.cache) {
    const MTLPixelFormat formats[] = {
        state.depth == 10 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm,
        state.depth == 10 ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm};
    textureValid = true;
    for (size_t plane = 0; plane < 2; ++plane) {
      auto result = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, state.cache, image, nullptr, formats[plane],
          CVPixelBufferGetWidthOfPlane(image, plane), CVPixelBufferGetHeightOfPlane(image, plane),
          plane, &textures[plane]);
      auto texture = textures[plane] ? CVMetalTextureGetTexture(textures[plane]) : nil;
      textureValid &=
          result == kCVReturnSuccess && texture && texture.pixelFormat == formats[plane];
    }
    if (textureValid) {
      id<MTLCommandQueue> queue = [state.device newCommandQueue];
      id<MTLCommandBuffer> command = [queue commandBuffer];
      id<MTLBuffer> readback =
          [state.device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
      id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
      if (queue && command && readback && readback.contents && blit) {
        for (size_t plane = 0; plane < 2; ++plane)
          [blit copyFromTexture:CVMetalTextureGetTexture(textures[plane])
                           sourceSlice:0
                           sourceLevel:0
                          sourceOrigin:MTLOriginMake(0, 0, 0)
                            sourceSize:MTLSizeMake(8, 8, 1)
                              toBuffer:readback
                     destinationOffset:plane * 2048
                destinationBytesPerRow:256
              destinationBytesPerImage:2048];
        [blit endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.status == MTLCommandBufferStatusCompleted) {
          auto bytes = static_cast<const uint8_t *>(readback.contents);
          for (size_t plane = 0; plane < 2; ++plane)
            for (size_t row = 0; row < 8; ++row)
              for (size_t col = 0; col < (plane ? 16 : 8) * (state.depth == 10 ? 2 : 1); ++col)
                checksum += bytes[plane * 2048 + row * 256 + col];
          readbackValid = checksum != 0;
        }
      }
    }
  }
  for (auto texture : textures)
    if (texture)
      CFRelease(texture);
  if (textureValid && readbackValid)
    ++state.gpu;
  CMVideoFormatDescriptionRef description = nullptr;
  CMSampleBufferRef sample = nullptr;
  auto formatStatus =
      CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, image, &description);
  CMSampleTimingInfo timing{duration, pts, kCMTimeInvalid};
  auto sampleStatus = formatStatus ? formatStatus
                                   : CMSampleBufferCreateReadyWithImageBuffer(
                                         kCFAllocatorDefault, image, description, &timing, &sample);
  bool sampleMetadata = false;
  if (sample) {
    auto extensions = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(
        CMSampleBufferGetFormatDescription(sample));
    sampleMetadata = [extensions[(__bridge id)kCMFormatDescriptionExtension_TransferFunction]
                         isEqual:(__bridge id)expected_transfer] &&
                     [extensions[(__bridge id)kCMFormatDescriptionExtension_ColorPrimaries]
                         isEqual:(__bridge id)kCVImageBufferColorPrimaries_ITU_R_2020];
    state.presentation.push_back(sample);
  }
  if (metadata && sampleMetadata && sampleStatus == noErr)
    ++state.valid;
  if (description)
    CFRelease(description);
  report(@{
    @"stage" : @"decoded",
    @"status" : @(status),
    @"flags" : @(flags),
    @"width" : @(width),
    @"height" : @(height),
    @"pixel_format" : @(format),
    @"ten_bit_video_range" : @(format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
    @"planes" : @(planes),
    @"iosurface" : @(surface != nullptr),
    @"allocation_bytes" : @(surface ? IOSurfaceGetAllocSize(surface) : 0),
    @"y_stride" : @(CVPixelBufferGetBytesPerRowOfPlane(image, 0)),
    @"uv_stride" : @(CVPixelBufferGetBytesPerRowOfPlane(image, 1)),
    @"bt2020_primaries" : @(primaries),
    @"hlg_transfer" : @(state.transfer != 16 && transfer),
    @"pq_transfer" : @(state.transfer == 16 && transfer),
    @"bt2020_matrix" : @(matrix),
    @"left_chroma_attachment" : @(chroma),
    @"metal_import" : @(textureValid),
    @"metal_readback" : @(readbackValid),
    @"readback_checksum" : @(checksum),
    @"sample_create_status" : @(sampleStatus),
    @"sample_hlg_bt2020" : @(state.transfer != 16 && sampleMetadata),
    @"sample_pq_bt2020" : @(state.transfer == 16 && sampleMetadata),
    @"pts_seconds" : @(CMTimeGetSeconds(pts))
  });
}
