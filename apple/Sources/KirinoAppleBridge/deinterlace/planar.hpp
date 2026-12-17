// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

namespace kd {
// The converter and both compute pipelines must use the same device.
inline id<MTLDevice> device() {
  static id<MTLDevice> value = MTLCreateSystemDefaultDevice();
  // Do not make a transient failure permanent across processor resets.
  return value ? value : MTLCreateSystemDefaultDevice();
}

inline bool planar(OSType format) {
  return format == kCVPixelFormatType_420YpCbCr8Planar ||
         format == kCVPixelFormatType_420YpCbCr8PlanarFullRange;
}

// Only the bridge makes planar inputs. The CV planes are tightly packed in a
// single shared buffer. Its private attachment never follows the NV12 output.
inline CFStringRef planar_key() { return CFSTR("org.libkirino.deinterlace.planes"); }

inline id<MTLBuffer> planar_buffer(CVPixelBufferRef pixel) {
  id buffer = CFBridgingRelease(CVBufferCopyAttachment(pixel, planar_key(), nullptr));
  return [buffer conformsToProtocol:@protocol(MTLBuffer)] ? buffer : nil;
}

inline size_t input_bytes(CVPixelBufferRef pixel) {
  // Core Video cannot report a contiguous size for separately described planes.
  return planar(CVPixelBufferGetPixelFormatType(pixel)) ? planar_buffer(pixel).allocatedSize
                                                        : CVPixelBufferGetDataSize(pixel);
}
} // namespace kd
