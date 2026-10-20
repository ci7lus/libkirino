// SPDX-License-Identifier: MPL-2.0
#include "KirinoFrameBridge.h"
#include "api/status_boundary.hpp"
#include <AudioToolbox/AudioToolbox.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

namespace {
struct Copy {
  CMBlockBufferRef block = nullptr;
  CMSampleBufferRef sample = nullptr;

  ~Copy() {
    if (sample)
      CFRelease(sample);
    if (block)
      CFRelease(block);
  }
};

template <class T> uint64_t process(uint8_t *data, size_t count, float gain, bool modify = true) {
  uint64_t nonfinite = 0;
  for (size_t n = 0; n < count; ++n) {
    T value;
    std::memcpy(&value, data + n * sizeof(T), sizeof(T));
    if constexpr (std::is_floating_point_v<T>) {
      if (!std::isfinite(value)) {
        value = 0;
        ++nonfinite;
      } else if (modify) {
        const double scaled = double(value) * gain;
        value = T(gain > 1 ? std::clamp(scaled, -1.0, 1.0) : scaled);
      }
    } else if (modify) {
      constexpr double offset = std::is_unsigned_v<T> ? 128 : 0;
      double scaled = std::round((double(value) - offset) * gain) + offset;
      value = T(std::clamp(scaled, double(std::numeric_limits<T>::min()),
                           double(std::numeric_limits<T>::max())));
    }
    if (modify)
      std::memcpy(data + n * sizeof(T), &value, sizeof(T));
  }
  return nonfinite;
}

uint64_t samples(uint8_t *data, size_t count, const AudioStreamBasicDescription &a, float gain,
                 bool modify = true) {
  if (a.mFormatFlags & kAudioFormatFlagIsFloat)
    return a.mBitsPerChannel == 32 ? process<float>(data, count, gain, modify)
                                   : process<double>(data, count, gain, modify);
  if (a.mBitsPerChannel == 8)
    return process<uint8_t>(data, count, gain, modify);
  if (a.mBitsPerChannel == 16)
    return process<int16_t>(data, count, gain, modify);
  return process<int32_t>(data, count, gain, modify);
}

struct AudioCopyLayout {
  CMFormatDescriptionRef format;
  const AudioStreamBasicDescription *format_info;
  CMBlockBufferRef block;
  CMItemCount frames;
  size_t bytes, sample_count;
  CMItemCount timing_count, size_count;
  size_t copy_bytes;
};

KirinoStatus inspect_audio_copy(CMSampleBufferRef source, AudioCopyLayout &out) {
  if (!source || !CMSampleBufferIsValid(source) || !CMSampleBufferDataIsReady(source))
    return KIRINO_INVALID_DATA;
  auto format = CMSampleBufferGetFormatDescription(source);
  if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Audio)
    return KIRINO_UNSUPPORTED;
  const auto *a = CMAudioFormatDescriptionGetStreamBasicDescription(format);
  if (!a || a->mFormatID != kAudioFormatLinearPCM ||
      !(a->mFormatFlags & kAudioFormatFlagIsPacked) ||
      (a->mFormatFlags & (kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsBigEndian |
                          kAudioFormatFlagIsAlignedHigh)) ||
      !std::isfinite(a->mSampleRate) || a->mSampleRate <= 0 || !a->mChannelsPerFrame ||
      a->mFramesPerPacket != 1)
    return KIRINO_UNSUPPORTED;
  bool floating = a->mFormatFlags & kAudioFormatFlagIsFloat,
       signed_integer = a->mFormatFlags & kAudioFormatFlagIsSignedInteger;
  if ((floating && (signed_integer || (a->mBitsPerChannel != 32 && a->mBitsPerChannel != 64))) ||
      (!floating && ((signed_integer && a->mBitsPerChannel != 16 && a->mBitsPerChannel != 32) ||
                     (!signed_integer && a->mBitsPerChannel != 8))))
    return KIRINO_UNSUPPORTED;
  const auto bytes_per_sample = a->mBitsPerChannel / 8;
  if (uint64_t(a->mChannelsPerFrame) * bytes_per_sample != a->mBytesPerFrame ||
      a->mBytesPerPacket != a->mBytesPerFrame)
    return KIRINO_UNSUPPORTED;
  auto frames = CMSampleBufferGetNumSamples(source);
  if (frames <= 0 || uint64_t(frames) > SIZE_MAX / a->mBytesPerFrame)
    return KIRINO_INVALID_DATA;
  const size_t bytes = size_t(frames) * a->mBytesPerFrame, count = bytes / bytes_per_sample;
  auto block = CMSampleBufferGetDataBuffer(source);
  if (!block || CMBlockBufferGetDataLength(block) != bytes)
    return KIRINO_INVALID_DATA;
  CMItemCount timings_needed = 0, sizes_needed = 0;
  auto status = CMSampleBufferGetSampleTimingInfoArray(source, 0, nullptr, &timings_needed);
  if (status != noErr && status != kCMSampleBufferError_ArrayTooSmall)
    return KIRINO_INVALID_DATA;
  status = CMSampleBufferGetSampleSizeArray(source, 0, nullptr, &sizes_needed);
  if (status != noErr && status != kCMSampleBufferError_ArrayTooSmall)
    return KIRINO_INVALID_DATA;
  size_t remaining = SIZE_MAX - bytes;
  if (timings_needed < 0 || sizes_needed < 0 ||
      uint64_t(timings_needed) > remaining / sizeof(CMSampleTimingInfo))
    return KIRINO_LIMIT;
  remaining -= size_t(timings_needed) * sizeof(CMSampleTimingInfo);
  if (uint64_t(sizes_needed) > remaining / sizeof(size_t))
    return KIRINO_LIMIT;
  out = {format,
         a,
         block,
         frames,
         bytes,
         count,
         timings_needed,
         sizes_needed,
         bytes + size_t(timings_needed) * sizeof(CMSampleTimingInfo) +
             size_t(sizes_needed) * sizeof(size_t)};
  return KIRINO_OK;
}
} // namespace

extern "C" KirinoStatus kirino_apple_audio_copy_cost(CMSampleBufferRef source, size_t *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = 0;
  return kirino::api::boundary([&] {
    AudioCopyLayout layout{};
    auto status = inspect_audio_copy(source, layout);
    if (status == KIRINO_OK)
      *out = layout.copy_bytes;
    return status;
  });
}

extern "C" KirinoStatus kirino_apple_audio_copy_with_gain(CMSampleBufferRef source, float gain,
                                                          size_t max_bytes, CMSampleBufferRef *out,
                                                          uint64_t *nonfinite_count) {
  if (out)
    *out = nullptr;
  if (nonfinite_count)
    *nonfinite_count = 0;
  if (!out || !nonfinite_count || !source || !CMSampleBufferIsValid(source) ||
      !CMSampleBufferDataIsReady(source) || !std::isfinite(gain) || gain < 0 || gain > 2)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    AudioCopyLayout layout{};
    auto status = inspect_audio_copy(source, layout);
    if (status != KIRINO_OK)
      return status;
    const auto format = layout.format;
    const auto *a = layout.format_info;
    auto block = layout.block;
    auto frames = layout.frames;
    auto bytes = layout.bytes, count = layout.sample_count;
    const bool floating = a->mFormatFlags & kAudioFormatFlagIsFloat;
    if (bytes > max_bytes)
      return KIRINO_LIMIT;
    char *original = nullptr;
    size_t contiguous = 0, total = 0;
    if (gain == 1 &&
        (!floating ||
         (CMBlockBufferGetDataPointer(block, 0, &contiguous, &total, &original) == noErr &&
          contiguous == bytes &&
          samples(reinterpret_cast<uint8_t *>(original), count, *a, gain, false) == 0))) {
      CFRetain(source);
      *out = source;
      return KIRINO_OK;
    }
    const auto timings_needed = layout.timing_count, sizes_needed = layout.size_count;
    if (layout.copy_bytes > max_bytes)
      return KIRINO_LIMIT;
    std::vector<CMSampleTimingInfo> timing(size_t(timings_needed), CMSampleTimingInfo{});
    std::vector<size_t> sizes(size_t(sizes_needed), 0);
    if (CMSampleBufferGetSampleTimingInfoArray(source, timings_needed, timing.data(), nullptr) !=
            noErr ||
        CMSampleBufferGetSampleSizeArray(source, sizes_needed, sizes.data(), nullptr) != noErr)
      return KIRINO_INVALID_DATA;
    Copy copy;
    if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, bytes, kCFAllocatorDefault,
                                           nullptr, 0, bytes, 0, &copy.block) != noErr)
      return KIRINO_NO_MEMORY;
    char *data = nullptr;
    if (CMBlockBufferAssureBlockMemory(copy.block) != noErr ||
        CMBlockBufferGetDataPointer(copy.block, 0, nullptr, nullptr, &data) != noErr ||
        CMBlockBufferCopyDataBytes(block, 0, bytes, data) != noErr)
      return KIRINO_INVALID_DATA;
    const auto nonfinite = samples(reinterpret_cast<uint8_t *>(data), count, *a, gain);
    if (CMSampleBufferCreateReady(kCFAllocatorDefault, copy.block, format, frames, timings_needed,
                                  timing.data(), sizes_needed, sizes.data(), &copy.sample) != noErr)
      return KIRINO_INVALID_DATA;
    CMPropagateAttachments(source, copy.sample);
    *nonfinite_count = nonfinite;
    *out = copy.sample;
    copy.sample = nullptr;
    return KIRINO_OK;
  });
}
