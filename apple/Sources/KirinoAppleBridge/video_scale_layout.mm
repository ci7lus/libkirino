// SPDX-License-Identifier: MPL-2.0
#include "video_scale_internal.hpp"
#import <Foundation/Foundation.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

extern "C" KirinoStatus kirino_apple_video_scale_layout(CMSampleBufferRef sample, uint32_t minimum,
                                                        KirinoAppleVideoScaleLayout *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  auto pixel = sample ? CMSampleBufferGetImageBuffer(sample) : nullptr;
  if (!pixel || minimum > 2160)
    return KIRINO_INVALID_DATA;
  auto w = CVPixelBufferGetWidth(pixel), h = CVPixelBufferGetHeight(pixel);
  if (!w || !h || w > INT32_MAX || h > INT32_MAX)
    return KIRINO_INVALID_DATA;
  out->width = int32_t(w);
  out->height = int32_t(h);
  if (!minimum || h >= minimum)
    return KIRINO_OK;
  auto aperture_value = CVBufferCopyAttachment(pixel, kCVImageBufferCleanApertureKey, nullptr);
  if (aperture_value) {
    NSDictionary *values = CFGetTypeID(aperture_value) == CFDictionaryGetTypeID()
                               ? (__bridge NSDictionary *)aperture_value
                               : nil;
    auto number = [&](CFStringRef key) {
      id entry = values[(__bridge NSString *)key];
      return [entry isKindOfClass:NSNumber.class] ? [entry doubleValue] : NAN;
    };
    double aw = number(kCVImageBufferCleanApertureWidthKey),
           ah = number(kCVImageBufferCleanApertureHeightKey),
           x = number(kCVImageBufferCleanApertureHorizontalOffsetKey),
           y = number(kCVImageBufferCleanApertureVerticalOffsetKey);
    CFRelease(aperture_value);
    if (!std::isfinite(aw) || !std::isfinite(ah) || !std::isfinite(x) || !std::isfinite(y) ||
        aw <= 0 || ah <= 0 ||
        !CGRectContainsRect(CGRectMake(0, 0, w, h),
                            CGRectMake((w - aw) / 2 + x, (h - ah) / 2 + y, aw, ah)))
      return KIRINO_UNSUPPORTED;
  }
  auto format = CMSampleBufferGetFormatDescription(sample);
  if (!format)
    return KIRINO_UNSUPPORTED;
  CGRect aperture = CMVideoFormatDescriptionGetCleanAperture(format, true);
  if (!std::isfinite(aperture.origin.x) || !std::isfinite(aperture.origin.y) ||
      !std::isfinite(aperture.size.width) || !std::isfinite(aperture.size.height) ||
      aperture.size.width <= 0 || aperture.size.height <= 0 ||
      !CGRectContainsRect(CGRectMake(0, 0, w, h), aperture))
    return KIRINO_UNSUPPORTED;
  uint64_t n = 1, d = 1;
  auto raw = CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nullptr);
  if (raw) {
    NSDictionary *sar =
        CFGetTypeID(raw) == CFDictionaryGetTypeID() ? (__bridge NSDictionary *)raw : nil;
    auto read = [&](CFStringRef key, uint64_t &value) {
      id entry = sar[(__bridge NSString *)key];
      if (![entry isKindOfClass:NSNumber.class])
        return false;
      double number = [entry doubleValue];
      if (!std::isfinite(number) || number < 1 || number > INT32_MAX ||
          std::floor(number) != number)
        return false;
      value = uint64_t(number);
      return true;
    };
    bool valid = read(kCVImageBufferPixelAspectRatioHorizontalSpacingKey, n) &&
                 read(kCVImageBufferPixelAspectRatioVerticalSpacingKey, d);
    CFRelease(raw);
    if (!valid)
      return KIRINO_UNSUPPORTED;
  }
  uint64_t height = (minimum + 1) & ~uint32_t(1);
  using Wide = __uint128_t;
  Wide p = Wide(w) * n * height, q = Wide(d) * h;
  if (p < q)
    return KIRINO_LIMIT;
  Wide width = std::max<Wide>(2, 2 * ((p + q) / (2 * q)));
  if (width > 3840)
    return KIRINO_LIMIT;
  out->required = true;
  out->width = int32_t(width);
  out->height = int32_t(height);
  out->clean_aperture =
      CGRectMake(aperture.origin.x * out->width / w, aperture.origin.y * height / h,
                 aperture.size.width * out->width / w, aperture.size.height * height / h);
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_apple_video_source_metadata(CMSampleBufferRef sample,
                                                           KirinoAppleVideoSourceMetadata *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  auto pixel = sample ? CMSampleBufferGetImageBuffer(sample) : nullptr;
  if (!pixel)
    return KIRINO_INVALID_DATA;
  auto value = CVBufferCopyAttachment(pixel, kirino::apple::video_origin_key, nullptr);
  if (!value)
    return KIRINO_AGAIN;
  kirino::apple::VideoOriginRecord record{};
  bool valid = CFGetTypeID(value) == CFDataGetTypeID() &&
               CFDataGetLength(static_cast<CFDataRef>(value)) == sizeof(record);
  if (valid)
    std::memcpy(&record, CFDataGetBytePtr(static_cast<CFDataRef>(value)), sizeof(record));
  CFRelease(value);
  if (!valid || record.version != 1 || record.source.video.width <= 0 ||
      record.source.video.height <= 0)
    return KIRINO_INVALID_DATA;
  *out = record.source;
  return KIRINO_OK;
}
