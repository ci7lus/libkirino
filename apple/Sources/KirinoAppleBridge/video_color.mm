// SPDX-License-Identifier: MPL-2.0
#include "KirinoVideoColor.h"
#import <Foundation/Foundation.h>
#include <algorithm>

namespace {
uint16_t declared_code(id value, bool range = false) {
  if (![value isKindOfClass:NSNumber.class])
    return 0;
  const auto code = [static_cast<NSNumber *>(value) longLongValue];
  return code > 0 && code <= UINT16_MAX && (range || code != 2) ? uint16_t(code) : 0;
}

template <auto Convert> uint16_t attached_code(CVPixelBufferRef pixel, CFStringRef key) {
  id value = CFBridgingRelease(CVBufferCopyAttachment(pixel, key, nullptr));
  if (![value isKindOfClass:NSString.class])
    return 0;
  auto code = Convert((__bridge CFStringRef)value);
  return code > 0 && code <= UINT16_MAX && code != 2 ? uint16_t(code) : 0;
}

template <auto StringForCode, auto CodeForString>
CFStringRef tag(uint16_t code, bool replace_tags) {
  if (!code || code == 2)
    return nullptr;
  auto value = StringForCode(code);
  if (value && replace_tags && CodeForString(value) != code)
    return nullptr;
  return value;
}
} // namespace

extern "C" KirinoStatus kirino_apple_video_color_read(CVPixelBufferRef pixel,
                                                      KirinoVideoColorInput *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!pixel)
    return KIRINO_INVALID_DATA;
  id raw = CFBridgingRelease(
      CVBufferCopyAttachment(pixel, CFSTR("org.libkirino.video-format"), nullptr));
  NSDictionary *declared = [raw isKindOfClass:NSDictionary.class] ? raw : nil;

  const struct {
    NSString *name;
    uint8_t bit;
  } fields[] = {{@"primaries", KIRINO_VIDEO_COLOR_PRIMARIES},
                {@"transfer", KIRINO_VIDEO_COLOR_TRANSFER},
                {@"matrix", KIRINO_VIDEO_COLOR_MATRIX},
                {@"range", KIRINO_VIDEO_COLOR_RANGE}};

  for (const auto &field : fields)
    if (declared[field.name])
      out->declared_fields |= field.bit;
  out->declared = {declared_code(declared[@"primaries"]), declared_code(declared[@"transfer"]),
                   declared_code(declared[@"matrix"]),
                   uint8_t(std::min<uint16_t>(255, declared_code(declared[@"range"], true)))};
  out->attached.primaries = attached_code<CVColorPrimariesGetIntegerCodePointForString>(
      pixel, kCVImageBufferColorPrimariesKey);
  out->attached.transfer = attached_code<CVTransferFunctionGetIntegerCodePointForString>(
      pixel, kCVImageBufferTransferFunctionKey);
  out->attached.matrix =
      attached_code<CVYCbCrMatrixGetIntegerCodePointForString>(pixel, kCVImageBufferYCbCrMatrixKey);
  switch (CVPixelBufferGetPixelFormatType(pixel)) {
  case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    out->attached.range = 1;
    out->bit_depth = 8;
    break;
  case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
    out->attached.range = 2;
    out->bit_depth = 8;
    break;
  case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
    out->attached.range = 1;
    out->bit_depth = 10;
    break;
  case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
    out->attached.range = 2;
    out->bit_depth = 10;
    break;
  }
  return KIRINO_OK;
}

extern "C" void kirino_apple_video_color_apply(CVPixelBufferRef pixel, KirinoVideoColorCodes color,
                                               bool replace_tags) {
  if (!pixel)
    return;
  color = kirino_video_color_canonical(color);

  const struct {
    CFStringRef key, value;
  } tags[] = {
      {kCVImageBufferColorPrimariesKey,
       tag<CVColorPrimariesGetStringForIntegerCodePoint,
           CVColorPrimariesGetIntegerCodePointForString>(color.primaries, replace_tags)},
      {kCVImageBufferTransferFunctionKey,
       tag<CVTransferFunctionGetStringForIntegerCodePoint,
           CVTransferFunctionGetIntegerCodePointForString>(color.transfer, replace_tags)},
      {kCVImageBufferYCbCrMatrixKey,
       tag<CVYCbCrMatrixGetStringForIntegerCodePoint, CVYCbCrMatrixGetIntegerCodePointForString>(
           color.matrix, replace_tags)}};

  for (auto pair : tags) {
    if (pair.value)
      CVBufferSetAttachment(pixel, pair.key, pair.value, kCVAttachmentMode_ShouldPropagate);
    else if (replace_tags)
      CVBufferRemoveAttachment(pixel, pair.key);
  }
}
