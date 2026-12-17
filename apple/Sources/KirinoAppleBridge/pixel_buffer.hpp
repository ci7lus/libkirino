/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "include/KirinoFailureDetail.h"
#include <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

namespace kirino::apple {
inline KirinoStatus pixel_failure(KirinoAppleFailureDetail *failure, CVReturn cv,
                                  KirinoStatus status) {
  if (failure)
    *failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                status,
                KIRINO_OK,
                KIRINO_APPLE_PLATFORM_CORE_VIDEO,
                cv,
                false,
                true,
                {}};
  return status;
}

inline KirinoStatus create_pixel_buffer(size_t width, size_t height, OSType format,
                                        CVPixelBufferRef *out, KirinoAppleFailureDetail *failure) {
  if (failure)
    *failure = {};
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  NSDictionary *attributes = @{
    (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
    (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
  };
  auto cv = CVPixelBufferCreate(kCFAllocatorDefault, width, height, format,
                                (__bridge CFDictionaryRef)attributes, out);
  if (cv == kCVReturnSuccess)
    return KIRINO_OK;
  return pixel_failure(failure, cv, KIRINO_NO_MEMORY);
}

} // namespace kirino::apple
