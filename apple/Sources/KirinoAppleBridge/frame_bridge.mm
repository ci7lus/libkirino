// SPDX-License-Identifier: MPL-2.0
#include "KirinoFrameBridge.h"
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "audio_downmix.hpp"
#include "pixel_buffer.hpp"
#include "video_backing.hpp"
#include <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>
extern "C" {
#include <libavutil/ambient_viewing_environment.h>
#include <libavutil/mastering_display_metadata.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <vector>

template <class T> struct CFGuard {
  T value = nullptr;

  ~CFGuard() {
    if (value)
      CFRelease(value);
  }
};

struct KirinoAppleVideoConverter {
  struct StorageKey {
    int width, height, source_format;
    OSType destination;
    bool operator==(const StorageKey &) const = default;
  };

  SwsContext *scaler = nullptr;
  CVPixelBufferPoolRef pool = nullptr;
  std::optional<StorageKey> key;

  std::shared_ptr<kirino::decode::VideoBudgetState> images;
  std::shared_ptr<kirino::decode::VideoLease> cache, workspace;

  explicit KirinoAppleVideoConverter(KirinoVideoBudget *budget)
      : images(kirino::decode::video_budget_state(budget)) {}

  KirinoAppleVideoConverter(const KirinoAppleVideoConverter &) = delete;
  KirinoAppleVideoConverter &operator=(const KirinoAppleVideoConverter &) = delete;

  ~KirinoAppleVideoConverter() { reset(); }

  void reset() {
    sws_freeContext(scaler);
    scaler = nullptr;
    workspace.reset();
    if (pool)
      CVPixelBufferPoolRelease(pool);
    pool = nullptr;
    cache.reset();
    key.reset();
  }

  KirinoStatus acquire(const StorageKey &requested, CVPixelBufferRef *out,
                       KirinoAppleFailureDetail *failure) {
    auto allocation_failure = [&](CVReturn cv) {
      if (failure)
        *failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                    KIRINO_NO_MEMORY,
                    KIRINO_OK,
                    KIRINO_APPLE_PLATFORM_CORE_VIDEO,
                    cv,
                    false,
                    true};
      return KIRINO_NO_MEMORY;
    };
    if (!key || *key != requested) {
      reset();
      auto bound = kirino::apple::video_image_bound(requested.width, requested.height);
      std::shared_ptr<kirino::decode::VideoLease> candidate_workspace;
      auto reserved = kirino::apple::reserve_video(
          images, kirino::decode::VideoStorage::workspace,
          64 * 1024 + 512 * (size_t(requested.width) + requested.height + 16), 0,
          candidate_workspace);
      if (reserved != KIRINO_OK)
        return reserved;
      std::shared_ptr<kirino::decode::VideoLease> candidate_cache;
      reserved = kirino::apple::reserve_video(images, kirino::decode::VideoStorage::cache,
                                              3 * bound, 3, candidate_cache);
      if (reserved != KIRINO_OK)
        return reserved;
      NSDictionary *attributes = @{
        (__bridge NSString *)kCVPixelBufferWidthKey : @(requested.width),
        (__bridge NSString *)kCVPixelBufferHeightKey : @(requested.height),
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(requested.destination),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
      };
      auto cv = CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr,
                                        (__bridge CFDictionaryRef)attributes, &pool);
      if (cv != kCVReturnSuccess)
        return allocation_failure(cv);
      cache = std::move(candidate_cache);
      workspace = std::move(candidate_workspace);
      key = requested;
    }
    NSDictionary *threshold = @{(__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @3};
    auto cv = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
        kCFAllocatorDefault, pool, (__bridge CFDictionaryRef)threshold, out);
    if (cv == kCVReturnWouldExceedAllocationThreshold)
      return kirino::apple::create_pixel_buffer(requested.width, requested.height,
                                                requested.destination, out, failure);
    if (cv != kCVReturnSuccess)
      return allocation_failure(cv);
    return KIRINO_OK;
  }
};

extern "C" KirinoStatus kirino_apple_video_converter_create(KirinoVideoBudget *budget,
                                                            KirinoAppleVideoConverter **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    *out = new KirinoAppleVideoConverter(budget);
    return KIRINO_OK;
  });
}

extern "C" void kirino_apple_video_converter_reset(KirinoAppleVideoConverter *converter) {
  if (converter)
    converter->reset();
}

extern "C" void kirino_apple_video_converter_destroy(KirinoAppleVideoConverter *converter) {
  delete converter;
}

template <auto StringForCode, auto CodeForString> static CFStringRef colour(int32_t code) {
  if (code <= 0 || code == 2)
    return nullptr;
  auto value = StringForCode(code);
  return value && CodeForString(value) == code ? value : nullptr;
}

// H.273 transfer characteristics 6, 14 and 15 use the BT.709 transfer function.
// CoreVideo has no separate string for them and names them ITU_R_709_2, which
// reads back as 1; the original code stays in the libkirino video-format record.
static int32_t transfer_function(int32_t code) {
  return code == 6 || code == 14 || code == 15 ? 1 : code;
}

static KirinoStatus hdr_metadata(CVPixelBufferRef pixel, const AVFrame *frame) {
  for (auto key :
       {kCVImageBufferMasteringDisplayColorVolumeKey, kCVImageBufferContentLightLevelInfoKey,
        kCVImageBufferAmbientViewingEnvironmentKey})
    CVBufferRemoveAttachment(pixel, key);
  std::array<uint8_t, 24> bytes{};
  size_t used = 0;
  auto number = [&](int64_t value, unsigned width) {
    if (value < 0 || uint64_t(value) >= (uint64_t(1) << (width * 8)))
      return false;
    for (unsigned n = width; n; --n)
      bytes[used++] = uint64_t(value) >> ((n - 1) * 8);
    return true;
  };
  auto rational = [&](AVRational value, int scale, unsigned width) {
    if (value.den <= 0 || value.num < 0)
      return false;
    const int64_t scaled = int64_t(value.num) * scale;
    return scaled % value.den == 0 && number(scaled / value.den, width);
  };
  auto attach = [&](CFStringRef key) {
    CFGuard<CFDataRef> data{CFDataCreate(nullptr, bytes.data(), used)};
    if (!data.value)
      return KIRINO_NO_MEMORY;
    CVBufferSetAttachment(pixel, key, data.value, kCVAttachmentMode_ShouldPropagate);
    used = 0;
    return KIRINO_OK;
  };
  if (auto side = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
    if (side->size < sizeof(AVMasteringDisplayMetadata))
      return KIRINO_INVALID_DATA;
    const auto &m = *reinterpret_cast<const AVMasteringDisplayMetadata *>(side->data);
    if (!m.has_primaries || !m.has_luminance)
      return KIRINO_UNSUPPORTED;
    // CoreVideo uses the standard G, B, R order; the native structure uses R, G, B.
    for (auto primary : {1, 2, 0})
      for (unsigned axis = 0; axis < 2; ++axis)
        if (!rational(m.display_primaries[primary][axis], 50000, 2))
          return KIRINO_INVALID_DATA;
    for (auto coordinate : m.white_point)
      if (!rational(coordinate, 50000, 2))
        return KIRINO_INVALID_DATA;
    if (!rational(m.max_luminance, 10000, 4) || !rational(m.min_luminance, 10000, 4))
      return KIRINO_INVALID_DATA;
    auto result = attach(kCVImageBufferMasteringDisplayColorVolumeKey);
    if (result != KIRINO_OK)
      return result;
  }
  if (auto side = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
    if (side->size < sizeof(AVContentLightMetadata))
      return KIRINO_INVALID_DATA;
    const auto &m = *reinterpret_cast<const AVContentLightMetadata *>(side->data);
    if (!number(m.MaxCLL, 2) || !number(m.MaxFALL, 2))
      return KIRINO_INVALID_DATA;
    auto result = attach(kCVImageBufferContentLightLevelInfoKey);
    if (result != KIRINO_OK)
      return result;
  }
  if (auto side = av_frame_get_side_data(frame, AV_FRAME_DATA_AMBIENT_VIEWING_ENVIRONMENT)) {
    if (side->size < sizeof(AVAmbientViewingEnvironment))
      return KIRINO_INVALID_DATA;
    const auto &m = *reinterpret_cast<const AVAmbientViewingEnvironment *>(side->data);
    if (!rational(m.ambient_illuminance, 10000, 4) || !rational(m.ambient_light_x, 50000, 2) ||
        !rational(m.ambient_light_y, 50000, 2))
      return KIRINO_INVALID_DATA;
    auto result = attach(kCVImageBufferAmbientViewingEnvironmentKey);
    if (result != KIRINO_OK)
      return result;
  }
  return KIRINO_OK;
}

static void metadata(CVPixelBufferRef pixel, const KirinoFrameView &v) {
  NSDictionary *source = @{
    @"primaries" : @(v.colour_primaries),
    @"transfer" : @(v.colour_transfer),
    @"matrix" : @(v.colour_matrix),
    @"range" : @(v.colour_range)
  };
  CVBufferSetAttachment(pixel, CFSTR("org.libkirino.video-format"),
                        (__bridge CFDictionaryRef)source, kCVAttachmentMode_ShouldPropagate);

  const struct {
    CFStringRef key;
    CFStringRef value;
  } colours[] = {
      {kCVImageBufferColorPrimariesKey,
       colour<CVColorPrimariesGetStringForIntegerCodePoint,
              CVColorPrimariesGetIntegerCodePointForString>(v.colour_primaries)},
      {kCVImageBufferTransferFunctionKey, colour<CVTransferFunctionGetStringForIntegerCodePoint,
                                                 CVTransferFunctionGetIntegerCodePointForString>(
                                              transfer_function(v.colour_transfer))},
      {kCVImageBufferYCbCrMatrixKey,
       colour<CVYCbCrMatrixGetStringForIntegerCodePoint, CVYCbCrMatrixGetIntegerCodePointForString>(
           v.colour_matrix)}};

  for (auto pair : colours) {
    if (pair.value)
      CVBufferSetAttachment(pixel, pair.key, pair.value, kCVAttachmentMode_ShouldPropagate);
    else
      CVBufferRemoveAttachment(pixel, pair.key);
  }
  if (v.sar_num > 0 && v.sar_den > 0) {
    NSDictionary *sar = @{
      (__bridge NSString *)kCVImageBufferPixelAspectRatioHorizontalSpacingKey : @(v.sar_num),
      (__bridge NSString *)kCVImageBufferPixelAspectRatioVerticalSpacingKey : @(v.sar_den)
    };
    CVBufferSetAttachment(pixel, kCVImageBufferPixelAspectRatioKey, (__bridge CFDictionaryRef)sar,
                          kCVAttachmentMode_ShouldPropagate);
  } else {
    CVBufferRemoveAttachment(pixel, kCVImageBufferPixelAspectRatioKey);
  }
  CFStringRef chroma = nullptr;
  switch (v.chroma_location) {
  case KIRINO_CHROMA_LEFT:
    chroma = kCVImageBufferChromaLocation_Left;
    break;
  case KIRINO_CHROMA_CENTER:
    chroma = kCVImageBufferChromaLocation_Center;
    break;
  case KIRINO_CHROMA_TOP_LEFT:
    chroma = kCVImageBufferChromaLocation_TopLeft;
    break;
  case KIRINO_CHROMA_TOP:
    chroma = kCVImageBufferChromaLocation_Top;
    break;
  case KIRINO_CHROMA_BOTTOM_LEFT:
    chroma = kCVImageBufferChromaLocation_BottomLeft;
    break;
  case KIRINO_CHROMA_BOTTOM:
    chroma = kCVImageBufferChromaLocation_Bottom;
    break;
  default:
    break;
  }
  for (auto key :
       {kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocationBottomFieldKey}) {
    if (chroma)
      CVBufferSetAttachment(pixel, key, chroma, kCVAttachmentMode_ShouldPropagate);
    else
      CVBufferRemoveAttachment(pixel, key);
  }
  CVBufferSetAttachment(pixel, CFSTR("org.libkirino.source-colour-range"),
                        (__bridge CFNumberRef) @(v.colour_range),
                        kCVAttachmentMode_ShouldPropagate);
  if (v.field_order == KIRINO_FIELD_TOP_FIRST || v.field_order == KIRINO_FIELD_BOTTOM_FIRST) {
    CVBufferSetAttachment(pixel, kCVImageBufferFieldCountKey, (__bridge CFNumberRef) @2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pixel, kCVImageBufferFieldDetailKey,
                          v.field_order == KIRINO_FIELD_TOP_FIRST
                              ? kCVImageBufferFieldDetailTemporalTopFirst
                              : kCVImageBufferFieldDetailTemporalBottomFirst,
                          kCVAttachmentMode_ShouldPropagate);
  } else {
    CVBufferRemoveAttachment(pixel, kCVImageBufferFieldCountKey);
    CVBufferRemoveAttachment(pixel, kCVImageBufferFieldDetailKey);
  }
}

extern "C" KirinoStatus
kirino_apple_video_converter_copy_pixel_buffer(KirinoAppleVideoConverter *converter,
                                               const KirinoFrame *frame, CVPixelBufferRef *out,
                                               KirinoAppleFailureDetail *failure) {
  if (failure)
    *failure = {};
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!converter)
    return KIRINO_INVALID_DATA;
  auto *native = kirino::apple::native_frame(frame);
  auto *view = kirino_frame_view(frame);
  if (!native || !view || view->kind != KIRINO_MEDIA_VIDEO)
    return KIRINO_INVALID_DATA;
  const auto &v = *view;
  if ((v.bit_depth != 8 && v.bit_depth != 10) || v.width <= 0 || v.height <= 0 || v.width > 7680 ||
      v.height > 4320 || v.colour_transfer == 16)
    return KIRINO_UNSUPPORTED;
  auto result = kirino::api::boundary([&] {
    @autoreleasepool {
      CFGuard<CVPixelBufferRef> pixel;
      if (v.hardware) {
        auto source = reinterpret_cast<CVPixelBufferRef>(native->data[3]);
        auto surface = source ? CVPixelBufferGetIOSurface(source) : nullptr;
        if (!surface)
          return KIRINO_UNSUPPORTED;
        auto wrapped =
            kirino::apple::wrap_video_backing(source, frame, {}, converter->images, &pixel.value);
        if (wrapped != KIRINO_OK)
          return wrapped;
        CVBufferPropagateAttachments(source, pixel.value);
      } else {
        auto format = v.bit_depth == 10 ? (v.colour_range == KIRINO_RANGE_FULL
                                               ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                                               : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
                                        : (v.colour_range == KIRINO_RANGE_FULL
                                               ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                               : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        auto bound = kirino::apple::video_image_bound(v.width, v.height);
        KirinoAppleLimitDetail ignored{};
        auto &limit = failure ? failure->limit : ignored;
        if (bound > converter->images->limits.max_image_bytes)
          return kirino::apple::exceed(limit, KIRINO_APPLE_BUDGET_IMAGE_BOUND, KIRINO_MEDIA_VIDEO,
                                       converter->images->limits.max_image_bytes, {}, bound);
        std::shared_ptr<kirino::decode::VideoLease> lease;
        auto reserved = kirino::apple::reserve_video(
            converter->images, kirino::decode::VideoStorage::image, bound, 1, lease, &limit);
        if (reserved != KIRINO_OK)
          return reserved;
        auto allocation =
            converter->acquire({v.width, v.height, native->format, format}, &pixel.value, failure);
        if (allocation != KIRINO_OK)
          return allocation;
        CVBufferRemoveAllAttachments(pixel.value);
        converter->scaler = sws_getCachedContext(
            converter->scaler, v.width, v.height, static_cast<AVPixelFormat>(native->format),
            v.width, v.height, v.bit_depth == 10 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12,
            SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!converter->scaler)
          return KIRINO_UNSUPPORTED;
        const int *coefficients =
            sws_getCoefficients(v.colour_matrix == 9 || v.colour_matrix == 10 ? SWS_CS_BT2020
                                : v.colour_matrix == 1                        ? SWS_CS_ITU709
                                                                              : SWS_CS_ITU601);
        int range = v.colour_range == KIRINO_RANGE_FULL;
        if (sws_setColorspaceDetails(converter->scaler, coefficients, range, coefficients, range, 0,
                                     1 << 16, 1 << 16) < 0)
          return KIRINO_UNSUPPORTED;
        auto cv = CVPixelBufferLockBaseAddress(pixel.value, 0);
        if (cv != kCVReturnSuccess) {
          if (failure)
            *failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                        KIRINO_IO_ERROR,
                        KIRINO_OK,
                        KIRINO_APPLE_PLATFORM_CORE_VIDEO,
                        cv,
                        false,
                        true};
          return KIRINO_IO_ERROR;
        }
        uint8_t *destination[] = {
            static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel.value, 0)),
            static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel.value, 1)), nullptr,
            nullptr};
        int strides[] = {static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel.value, 0)),
                         static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel.value, 1)), 0,
                         0};
        auto rows = sws_scale(converter->scaler, native->data, native->linesize, 0, v.height,
                              destination, strides);
        CVPixelBufferUnlockBaseAddress(pixel.value, 0);
        if (rows != v.height)
          return KIRINO_IO_ERROR;
        auto actual = kirino::apple::video_image_bytes(pixel.value);
        if (!actual || actual > bound || !lease->resize(actual))
          return kirino::apple::exceed(limit, KIRINO_APPLE_BUDGET_IMAGE_BOUND, KIRINO_MEDIA_VIDEO,
                                       bound, {}, actual);
        CFGuard<CVPixelBufferRef> wrapped;
        auto status = kirino::apple::wrap_video_backing(pixel.value, nullptr, std::move(lease),
                                                        converter->images, &wrapped.value);
        if (status != KIRINO_OK)
          return status;
        CFRelease(pixel.value);
        pixel.value = wrapped.value;
        wrapped.value = nullptr;
      }
      CVBufferRemoveAttachment(pixel.value, kCVImageBufferCGColorSpaceKey);
      metadata(pixel.value, v);
      auto hdr = hdr_metadata(pixel.value, native);
      if (hdr != KIRINO_OK)
        return hdr;
      *out = pixel.value;
      pixel.value = nullptr;
      return KIRINO_OK;
    }
  });
  return result;
}

extern "C" KirinoStatus kirino_apple_copy_video_sample(CMSampleBufferRef source,
                                                       KirinoVideoBudget *budget, size_t max_bytes,
                                                       CMSampleBufferRef *out, size_t *bytes) {
  if (!out || !bytes)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  *bytes = 0;
  auto image = source ? CMSampleBufferGetImageBuffer(source) : nullptr;
  if (!image || !CMSampleBufferIsValid(source))
    return KIRINO_INVALID_DATA;
  auto format = CVPixelBufferGetPixelFormatType(image);
  bool ten_bit = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                 format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
  if (!ten_bit && format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
      format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
    return KIRINO_UNSUPPORTED;
  auto width = CVPixelBufferGetWidth(image);
  auto height = CVPixelBufferGetHeight(image);
  if (!width || !height || width > 7680 || height > 4320 || CVPixelBufferGetPlaneCount(image) != 2)
    return KIRINO_UNSUPPORTED;
  if ((width * height * 3 * (ten_bit ? 2 : 1) + 1) / 2 > max_bytes)
    return KIRINO_LIMIT;
  return kirino::api::boundary([&] {
    @autoreleasepool {
      auto images = budget ? kirino::decode::video_budget_state(budget)
                           : kirino::apple::video_backing_budget(image);
      if (!images)
        images = kirino::decode::video_budget_state(nullptr);
      auto bound = kirino::apple::video_image_bound(width, height);
      if (bound > images->limits.max_image_bytes)
        return KIRINO_LIMIT;
      std::shared_ptr<kirino::decode::VideoLease> lease;
      auto reserved = kirino::apple::reserve_video(images, kirino::decode::VideoStorage::image,
                                                   bound, 1, lease);
      if (reserved != KIRINO_OK)
        return reserved;
      CFGuard<CVPixelBufferRef> copy;
      NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
      };
      if (CVPixelBufferCreate(nullptr, width, height, format, (__bridge CFDictionaryRef)attrs,
                              &copy.value) != kCVReturnSuccess)
        return KIRINO_NO_MEMORY;
      auto size = kirino::apple::video_image_bytes(copy.value);
      if (!size || size > bound || !lease->resize(size) || size > max_bytes)
        return KIRINO_LIMIT;
      if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return KIRINO_IO_ERROR;
      if (CVPixelBufferLockBaseAddress(copy.value, 0) != kCVReturnSuccess) {
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        return KIRINO_IO_ERROR;
      }
      for (size_t plane = 0; plane < 2; ++plane) {
        auto rows = CVPixelBufferGetHeightOfPlane(copy.value, plane);
        auto stride = CVPixelBufferGetBytesPerRowOfPlane(copy.value, plane);
        auto source_stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        auto *destination =
            static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(copy.value, plane));
        auto *input =
            static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
        for (size_t row = 0; row < rows; ++row) {
          memset(destination + row * stride, 0, stride);
          memcpy(destination + row * stride, input + row * source_stride,
                 std::min(stride, source_stride));
        }
      }
      CVPixelBufferUnlockBaseAddress(copy.value, 0);
      CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
      CFGuard<CVPixelBufferRef> wrapped;
      auto wrapped_status = kirino::apple::wrap_video_backing(copy.value, nullptr, std::move(lease),
                                                              images, &wrapped.value);
      if (wrapped_status != KIRINO_OK)
        return wrapped_status;
      CFRelease(copy.value);
      copy.value = wrapped.value;
      wrapped.value = nullptr;
      CVBufferPropagateAttachments(image, copy.value);
      auto source_description = CMSampleBufferGetFormatDescription(source);
      for (auto key : {kCMFormatDescriptionExtension_ColorPrimaries,
                       kCMFormatDescriptionExtension_TransferFunction,
                       kCMFormatDescriptionExtension_YCbCrMatrix,
                       kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
                       kCMFormatDescriptionExtension_ContentLightLevelInfo,
                       kCMFormatDescriptionExtension_AmbientViewingEnvironment}) {
        auto value = CMFormatDescriptionGetExtension(source_description, key);
        if (value)
          CVBufferSetAttachment(copy.value, key, value, kCVAttachmentMode_ShouldPropagate);
        else
          CVBufferRemoveAttachment(copy.value, key);
      }
      CVBufferRemoveAttachment(copy.value, kCVImageBufferCGColorSpaceKey);
      CFGuard<CMVideoFormatDescriptionRef> description;
      if (CMVideoFormatDescriptionCreateForImageBuffer(nullptr, copy.value, &description.value) !=
          noErr)
        return KIRINO_IO_ERROR;
      CMSampleTimingInfo timing{CMSampleBufferGetDuration(source),
                                CMSampleBufferGetPresentationTimeStamp(source),
                                CMSampleBufferGetDecodeTimeStamp(source)};
      CFGuard<CMSampleBufferRef> sample;
      if (CMSampleBufferCreateReadyWithImageBuffer(nullptr, copy.value, description.value, &timing,
                                                   &sample.value) != noErr)
        return KIRINO_IO_ERROR;
      auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample.value, true);
      auto attachment = static_cast<CFMutableDictionaryRef>(
          const_cast<void *>(CFArrayGetValueAtIndex(attachments, 0)));
      CFDictionarySetValue(attachment, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
      *bytes = size;
      *out = sample.value;
      sample.value = nullptr;
      return KIRINO_OK;
    }
  });
}

// 22.2 labels follow the CoreAudio CICP_13 expansion by position. FFmpeg's
// 22.2 FL/FR are the +-60 degree pair (aacdec CPE2, output first), which
// CICP_13 positions 1/2 expand to LeftWide/RightWide; FLc/FRc are the +-30
// degree pair at positions 7/8, Left/Right. The two LFE positions are LFE2
// and LFE3, so a 22.2 frame keeps both LFE channels distinct.
static AudioChannelLabel channel_label(KirinoAudioChannel channel, bool arib) {
  switch (channel) {
  case KIRINO_CHANNEL_FRONT_LEFT:
    return arib ? kAudioChannelLabel_LeftWide : kAudioChannelLabel_Left;
  case KIRINO_CHANNEL_FRONT_RIGHT:
    return arib ? kAudioChannelLabel_RightWide : kAudioChannelLabel_Right;
  case KIRINO_CHANNEL_FRONT_CENTER:
    return kAudioChannelLabel_Center;
  case KIRINO_CHANNEL_LFE:
    return arib ? kAudioChannelLabel_LFE2 : kAudioChannelLabel_LFEScreen;
  case KIRINO_CHANNEL_BACK_LEFT:
    return kAudioChannelLabel_RearSurroundLeft;
  case KIRINO_CHANNEL_BACK_RIGHT:
    return kAudioChannelLabel_RearSurroundRight;
  case KIRINO_CHANNEL_SIDE_LEFT:
    return arib ? kAudioChannelLabel_LeftSideSurround : kAudioChannelLabel_LeftSurround;
  case KIRINO_CHANNEL_SIDE_RIGHT:
    return arib ? kAudioChannelLabel_RightSideSurround : kAudioChannelLabel_RightSurround;
  case KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER:
    return arib ? kAudioChannelLabel_Left : kAudioChannelLabel_LeftWide;
  case KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER:
    return arib ? kAudioChannelLabel_Right : kAudioChannelLabel_RightWide;
  case KIRINO_CHANNEL_BACK_CENTER:
    return kAudioChannelLabel_CenterSurround;
  case KIRINO_CHANNEL_TOP_CENTER:
    return kAudioChannelLabel_TopCenterSurround;
  case KIRINO_CHANNEL_TOP_FRONT_LEFT:
    return kAudioChannelLabel_VerticalHeightLeft;
  case KIRINO_CHANNEL_TOP_FRONT_CENTER:
    return kAudioChannelLabel_VerticalHeightCenter;
  case KIRINO_CHANNEL_TOP_FRONT_RIGHT:
    return kAudioChannelLabel_VerticalHeightRight;
  case KIRINO_CHANNEL_TOP_BACK_LEFT:
    return kAudioChannelLabel_LeftTopRear;
  case KIRINO_CHANNEL_TOP_BACK_CENTER:
    return kAudioChannelLabel_CenterTopRear;
  case KIRINO_CHANNEL_TOP_BACK_RIGHT:
    return kAudioChannelLabel_RightTopRear;
  case KIRINO_CHANNEL_LFE2:
    return kAudioChannelLabel_LFE3;
  case KIRINO_CHANNEL_TOP_SIDE_LEFT:
    return kAudioChannelLabel_LeftTopMiddle;
  case KIRINO_CHANNEL_TOP_SIDE_RIGHT:
    return kAudioChannelLabel_RightTopMiddle;
  case KIRINO_CHANNEL_BOTTOM_FRONT_CENTER:
    return kAudioChannelLabel_CenterBottom;
  case KIRINO_CHANNEL_BOTTOM_FRONT_LEFT:
    return kAudioChannelLabel_LeftBottom;
  case KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT:
    return kAudioChannelLabel_RightBottom;
  default:
    return kAudioChannelLabel_Unknown;
  }
}

namespace kirino::apple {
KirinoStatus downmix_pcm(const AVFrame *native, const KirinoFrameView &v, const KirinoAudioMix &mix,
                         kirino::decode::MixTarget target, std::vector<float> &out) {
  const auto matrix =
      kirino::decode::downmix_matrix(mix, v.channel_order, v.channels, v.audio_layout, target);
  if (!native || !matrix)
    return KIRINO_UNSUPPORTED;
  const AVChannelLayout five = AV_CHANNEL_LAYOUT_5POINT1, two = AV_CHANNEL_LAYOUT_STEREO;
  const auto &layout = target == kirino::decode::MixTarget::surround ? five : two;
  SwrContext *raw = nullptr;
  auto cleanup = [](SwrContext *p) { swr_free(&p); };
  if (swr_alloc_set_opts2(&raw, &layout, AV_SAMPLE_FMT_FLT, v.sample_rate, &native->ch_layout,
                          static_cast<AVSampleFormat>(native->format), v.sample_rate, 0,
                          nullptr) < 0)
    return KIRINO_NO_MEMORY;
  std::unique_ptr<SwrContext, decltype(cleanup)> context(raw, cleanup);
  // The explicit matrix replaces swresample's automatic one, which drops
  // most 22.2 positions; no rematrix volume or normalisation applies.
  if (swr_set_matrix(raw, matrix->data(), int(kirino::decode::mix_inputs)) < 0 || swr_init(raw) < 0)
    return KIRINO_UNSUPPORTED;
  out.assign(size_t(v.sample_count) * size_t(layout.nb_channels), 0.f);
  uint8_t *destination[] = {reinterpret_cast<uint8_t *>(out.data())};
  const uint8_t *source[kirino::max_audio_channels]{};
  for (size_t i = 0; i < v.plane_count; ++i)
    source[i] = native->extended_data[i];
  // Equal rates: the whole frame converts with no delayed tail.
  if (swr_convert(raw, destination, v.sample_count, source, v.sample_count) != v.sample_count)
    return KIRINO_IO_ERROR;
  // ARIB STD-B21 6.2.1(7-1): an overload must not wrap. Clip at full scale
  // here, before and independent of the downstream user gain.
  for (auto &sample : out)
    sample = std::isfinite(sample) ? std::clamp(sample, -1.f, 1.f) : 0.f;
  return KIRINO_OK;
}
} // namespace kirino::apple

extern "C" KirinoStatus kirino_apple_copy_audio_sample(const KirinoFrame *frame,
                                                       KirinoAppleAudioOutput output,
                                                       CMSampleBufferRef *out,
                                                       KirinoAppleFailureDetail *failure) {
  if (failure)
    *failure = {};
  auto platform_failure = [&](OSStatus code, KirinoStatus status) {
    if (failure)
      *failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                  status,
                  KIRINO_OK,
                  KIRINO_APPLE_PLATFORM_OS_STATUS,
                  code,
                  false,
                  true};
    return status;
  };
  if (!out || output < KIRINO_APPLE_AUDIO_DIRECT || output > KIRINO_APPLE_AUDIO_STEREO)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  auto *native = kirino::apple::native_frame(frame);
  auto *view = kirino_frame_view(frame);
  KirinoAudioMix mix{};
  if (!native || !view || view->kind != KIRINO_MEDIA_AUDIO || !view->pts.valid ||
      kirino_frame_audio_mix(frame, &mix) != KIRINO_OK)
    return KIRINO_INVALID_DATA;
  const auto &v = *view;
  if (v.channels < 1 || size_t(v.channels) > kirino::max_audio_channels || v.sample_count < 1 ||
      v.sample_rate < 1 || v.audio_layout == KIRINO_LAYOUT_UNKNOWN)
    return KIRINO_UNSUPPORTED;
  // Any other layout passes when every channel has its own known label.
  if (v.audio_layout == KIRINO_LAYOUT_CUSTOM) {
    std::array<AudioChannelLabel, kirino::max_audio_channels> labels{};
    for (int i = 0; i < v.channels; ++i) {
      labels[i] = channel_label(v.channel_order[i], false);
      if (labels[i] == kAudioChannelLabel_Unknown ||
          std::find(labels.begin(), labels.begin() + i, labels[i]) != labels.begin() + i)
        return KIRINO_UNSUPPORTED;
    }
  }
  const int limit = output == KIRINO_APPLE_AUDIO_SURROUND ? 6
                    : output == KIRINO_APPLE_AUDIO_STEREO ? 2
                                                          : 24;
  const bool convert = v.channels > limit;
  return kirino::api::boundary([&] {
    std::vector<uint8_t> pcm;
    std::array<AudioChannelLabel, kirino::max_audio_channels> labels{};
    int channels = v.channels;
    if (convert) {
      std::vector<float> mixed;
      const auto target = output == KIRINO_APPLE_AUDIO_SURROUND
                              ? kirino::decode::MixTarget::surround
                              : kirino::decode::MixTarget::stereo;
      if (auto status = kirino::apple::downmix_pcm(native, v, mix, target, mixed);
          status != KIRINO_OK)
        return status;
      static constexpr KirinoAudioChannel surround[] = {
          KIRINO_CHANNEL_FRONT_LEFT, KIRINO_CHANNEL_FRONT_RIGHT, KIRINO_CHANNEL_FRONT_CENTER,
          KIRINO_CHANNEL_LFE,        KIRINO_CHANNEL_SIDE_LEFT,   KIRINO_CHANNEL_SIDE_RIGHT};
      channels = target == kirino::decode::MixTarget::surround ? 6 : 2;
      for (int i = 0; i < channels; ++i)
        labels[i] = channel_label(surround[i], false);
      pcm.resize(mixed.size() * sizeof(float));
      std::memcpy(pcm.data(), mixed.data(), pcm.size());
    } else {
      SwrContext *raw = nullptr;
      auto cleanup = [](SwrContext *p) { swr_free(&p); };
      if (swr_alloc_set_opts2(&raw, &native->ch_layout, AV_SAMPLE_FMT_FLT, v.sample_rate,
                              &native->ch_layout, static_cast<AVSampleFormat>(native->format),
                              v.sample_rate, 0, nullptr) < 0)
        return KIRINO_NO_MEMORY;
      std::unique_ptr<SwrContext, decltype(cleanup)> context(raw, cleanup);
      if (swr_init(raw) < 0)
        return KIRINO_UNSUPPORTED;
      pcm.resize(static_cast<size_t>(v.sample_count) * v.channels * sizeof(float));
      uint8_t *destination[] = {pcm.data()};
      const uint8_t *source[kirino::max_audio_channels]{};
      for (size_t i = 0; i < v.plane_count; ++i)
        source[i] = native->extended_data[i];
      if (swr_convert(raw, destination, v.sample_count, source, v.sample_count) != v.sample_count)
        return KIRINO_IO_ERROR;
      for (int i = 0; i < v.channels; ++i)
        labels[i] = channel_label(v.channel_order[i], v.audio_layout == KIRINO_LAYOUT_22_2);
    }
    AudioStreamBasicDescription asbd{};
    asbd.mSampleRate = v.sample_rate;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    asbd.mFramesPerPacket = 1;
    asbd.mChannelsPerFrame = channels;
    asbd.mBitsPerChannel = 32;
    asbd.mBytesPerFrame = asbd.mBytesPerPacket = channels * sizeof(float);
    std::vector<uint8_t> layout_bytes(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                      channels * sizeof(AudioChannelDescription));
    auto *layout = reinterpret_cast<AudioChannelLayout *>(layout_bytes.data());
    layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
    layout->mNumberChannelDescriptions = channels;
    for (int i = 0; i < channels; ++i)
      layout->mChannelDescriptions[i].mChannelLabel = labels[i];
    CFGuard<CMAudioFormatDescriptionRef> format;
    auto platform = CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, layout_bytes.size(),
                                                   layout, 0, nullptr, nullptr, &format.value);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_UNSUPPORTED);
    CFGuard<CMBlockBufferRef> block;
    platform = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, pcm.size(),
                                                  kCFAllocatorDefault, nullptr, 0, pcm.size(), 0,
                                                  &block.value);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_NO_MEMORY);
    platform = CMBlockBufferReplaceDataBytes(pcm.data(), block.value, 0, pcm.size());
    if (platform != noErr)
      return platform_failure(platform, KIRINO_IO_ERROR);
    CMSampleTimingInfo timing{CMTimeMake(1, v.sample_rate),
                              CMTimeMake(v.pts.value, v.pts.timescale), kCMTimeInvalid};
    size_t sample_size = asbd.mBytesPerFrame;
    CFGuard<CMSampleBufferRef> sample;
    platform =
        CMSampleBufferCreateReady(kCFAllocatorDefault, block.value, format.value, v.sample_count, 1,
                                  &timing, 1, &sample_size, &sample.value);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_IO_ERROR);
    *out = sample.value;
    sample.value = nullptr;
    return KIRINO_OK;
  });
}
