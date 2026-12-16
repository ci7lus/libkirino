// SPDX-License-Identifier: MPL-2.0
#import "KirinoMediaReader.h"
#include "annex_b.hpp"
#include "check.hpp"
#import "cursor_navigation.h"
#import "format_reader.h"
#include "input_probe_fixture.hpp"
#include "latm_initialization_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_live_fixture.hpp"
#include "mmt_package_fixture.hpp"
#import "reader_session.h"
#import <MediaExtension/MEError.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

typedef void (^ReadCompletion)(NSData *, NSError *);

enum class ReadMode {
  inline_read,
  delayed,
  fail,
  early_eof,
  eof_error,
  oversized,
  held,
  grow_after_read
};

@interface IncrementalOptions : MEFormatReaderInstantiationOptions
@end

@implementation IncrementalOptions

- (BOOL)allowIncrementalFragmentParsing {
  return YES;
}

@end

@interface TestByteSource : NSObject
- (instancetype)initWithBytes:(NSData *)bytes mode:(ReadMode)mode;
- (void)readDataOfLength:(size_t)length
              fromOffset:(int64_t)offset
       completionHandler:(ReadCompletion)completion;
- (ReadCompletion)takeHeldRequest;
- (void)holdFutureReads;
- (size_t)bytesRead;
- (size_t)readCount;
- (size_t)shortReadCount;
- (size_t)lengthQueryCount;
@property(nonatomic) int64_t fileLength;
@end

@implementation TestByteSource {
  NSData *_bytes;
  ReadMode _mode;
  std::atomic_size_t _bytesRead;
  std::atomic_size_t _readCount;
  std::atomic_size_t _shortReadCount;
  std::atomic_size_t _lengthQueryCount;
  std::atomic_bool _reading;
  dispatch_semaphore_t _heldSignal;
  ReadCompletion _held;
}

@synthesize fileLength = _fileLength;

- (instancetype)initWithBytes:(NSData *)bytes mode:(ReadMode)mode {
  if ((self = [super init])) {
    _bytes = bytes;
    _mode = mode;
    _fileLength = static_cast<int64_t>(bytes.length);
    _heldSignal = dispatch_semaphore_create(0);
  }
  return self;
}

- (size_t)bytesRead {
  return _bytesRead;
}

- (size_t)readCount {
  return _readCount;
}

- (size_t)shortReadCount {
  return _shortReadCount;
}

- (size_t)lengthQueryCount {
  return _lengthQueryCount;
}

- (int64_t)fileLength {
  ++_lengthQueryCount;
  return _fileLength;
}

- (void)holdFutureReads {
  _mode = ReadMode::held;
}

- (ReadCompletion)takeHeldRequest {
  CHECK_EQ(dispatch_semaphore_wait(_heldSignal, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)),
           0);
  auto completion = _held;
  _held = nil;
  return completion;
}

- (void)readDataOfLength:(size_t)length
              fromOffset:(int64_t)offset
       completionHandler:(ReadCompletion)completion {
  if (offset < 0 || offset >= self.fileLength || !length ||
      length > static_cast<size_t>(self.fileLength - offset) || _reading.exchange(true))
    std::abort();
  ++_readCount;
  if (_mode == ReadMode::held) {
    _held = completion;
    dispatch_semaphore_signal(_heldSignal);
    return;
  }
  if (_mode == ReadMode::fail) {
    completion(nil, [NSError errorWithDomain:NSPOSIXErrorDomain code:EIO userInfo:nil]);
    return;
  }
  if (_mode == ReadMode::early_eof && offset > 0) {
    completion([NSData data], nil);
    return;
  }
  if (_mode == ReadMode::eof_error) {
    completion(nil, [NSError errorWithDomain:MediaExtensionErrorDomain
                                        code:MEErrorEndOfStream
                                    userInfo:nil]);
    return;
  }
  if (_mode == ReadMode::oversized) {
    completion([NSMutableData dataWithLength:length + 1], nil);
    return;
  }
  if (static_cast<size_t>(offset) >= _bytes.length) {
    _reading = false;
    completion([NSData data], nil);
    return;
  }
  const auto available = std::min(length, _bytes.length - static_cast<size_t>(offset));
  const auto count = _mode == ReadMode::delayed ? std::min(available, size_t(1024)) : available;
  NSData *data = [_bytes subdataWithRange:NSMakeRange(static_cast<NSUInteger>(offset), count)];
  void (^deliver)(void) = ^{
    self->_bytesRead += count;
    if (count < length)
      ++self->_shortReadCount;
    if (self->_mode == ReadMode::grow_after_read && self->_readCount == 1)
      self.fileLength += 188;
    self->_reading = false;
    completion(data, nil);
  };
  if (_mode == ReadMode::delayed) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_MSEC),
                   dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), deliver);
  } else {
    deliver();
  }
}

@end

@interface ShrinkingByteSource : TestByteSource
@end

@implementation ShrinkingByteSource {
  unsigned _lengthQueries;
}

- (int64_t)fileLength {
  const auto length = [super fileLength];
  return ++_lengthQueries <= 2 ? length + 188 : length;
}

@end

namespace {
template <class T, class Start> T await(Start start, NSError **error = nullptr) {
  auto signal = dispatch_semaphore_create(0);
  __block T value{};
  __block NSError *failure = nil;
  start(^(T result, NSError *err) {
    value = result;
    failure = err;
    dispatch_semaphore_signal(signal);
  });
  CHECK_EQ(dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, 7 * NSEC_PER_SEC)), 0);
  if (error)
    *error = failure;
  else if (failure)
    throw std::runtime_error(failure.description.UTF8String);
  return value;
}

id<MEFormatReader> open(TestByteSource *source, NSError **error = nullptr,
                        MEFormatReaderInstantiationOptions *options = nil) {
  id<MEFormatReaderExtension> factory = [KirinoFormatReaderExtension new];
  return [factory formatReaderWithByteSource:(MEByteSource *)source options:options error:error];
}

void check_error(NSError *error, MEError code) {
  CHECK([error.domain isEqualToString:MediaExtensionErrorDomain]);
  CHECK_EQ(error.code, code);
}

void check_reason(NSError *error, NSString *reason) {
  CHECK([error.userInfo[@"io.github.ci7lus.libkirino.media-reader.reason"] isEqualToString:reason]);
}

NSArray<id<METrackReader>> *tracks(id<MEFormatReader> reader) {
  return await<NSArray<id<METrackReader>> *>(
      [&](auto completion) { [reader loadTrackReadersWithCompletionHandler:completion]; });
}

id<MESampleCursor> first(id<METrackReader> track) {
  return await<id<MESampleCursor>>([&](auto completion) {
    [track generateSampleCursorAtFirstSampleInDecodeOrderWithCompletionHandler:completion];
  });
}

id<MESampleCursor> last(id<METrackReader> track) {
  return await<id<MESampleCursor>>([&](auto completion) {
    [track generateSampleCursorAtLastSampleInDecodeOrderWithCompletionHandler:completion];
  });
}

id<MESampleCursor> at(id<METrackReader> track, CMTime pts) {
  return await<id<MESampleCursor>>([&](auto completion) {
    [track generateSampleCursorAtPresentationTimeStamp:pts completionHandler:completion];
  });
}

int64_t step(id<MESampleCursor> cursor, int64_t n, bool presentation = false) {
  return await<int64_t>([&](auto completion) {
    if (presentation)
      [cursor stepInPresentationOrderByCount:n completionHandler:completion];
    else
      [cursor stepInDecodeOrderByCount:n completionHandler:completion];
  });
}

struct TimeStep {
  CMTime actual;
  BOOL pinned;
};

TimeStep step_time(id<MESampleCursor> cursor, CMTime delta, bool presentation = false,
                   NSError **error = nullptr) {
  return await<TimeStep>(
      [&](auto completion) {
        auto handler = ^(CMTime actual, BOOL pinned, NSError *failure) {
          completion(TimeStep{actual, pinned}, failure);
        };
        if (presentation)
          [cursor stepByPresentationTime:delta completionHandler:handler];
        else
          [cursor stepByDecodeTime:delta completionHandler:handler];
      },
      error);
}

CMSampleBufferRef retain_buffer(id<MESampleCursor> start, id<MESampleCursor> end,
                                NSError **error = nullptr) {
  return await<CMSampleBufferRef>(
      [&](auto completion) {
        [start loadSampleBufferContainingSamplesToEndCursor:end
                                          completionHandler:^(CMSampleBufferRef buffer,
                                                              NSError *failure) {
                                            if (buffer)
                                              CFRetain(buffer);
                                            completion(buffer, failure);
                                          }];
      },
      error);
}

std::vector<size_t> fixture_pes_offsets(NSData *bytes, int pid) {
  std::vector<size_t> offsets;
  const auto *data = static_cast<const uint8_t *>(bytes.bytes);
  CHECK_EQ(bytes.length % 188, 0u);
  for (size_t offset = 0; offset < bytes.length; offset += 188) {
    const auto *packet = data + offset;
    if (((packet[1] & 31) << 8 | packet[2]) == pid && (packet[1] & 0x40))
      offsets.push_back(offset);
  }
  return offsets;
}

std::vector<uint8_t> fixture_first_video_pes_payload(NSData *bytes) {
  const auto offsets = fixture_pes_offsets(bytes, 0x100);
  CHECK_EQ(offsets.size(), 12u);
  std::vector<uint8_t> pes;
  const auto *data = static_cast<const uint8_t *>(bytes.bytes);
  for (auto offset = offsets[0]; offset < offsets[1]; offset += 188) {
    const auto *packet = data + offset;
    if (((packet[1] & 31) << 8 | packet[2]) != 0x100 || !(packet[3] & 0x10))
      continue;
    const auto start = packet[3] & 0x20 ? 5 + packet[4] : 4;
    CHECK_LE(start, 188);
    pes.insert(pes.end(), packet + start, packet + 188);
  }
  CHECK_GT(pes.size(), 9u);
  CHECK(pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && pes[3] == 0xe0);
  const size_t start = 9 + pes[8];
  CHECK_GT(pes.size(), start);
  return {pes.begin() + start, pes.end()};
}

std::vector<std::span<const uint8_t>> fixture_nal_units(std::span<const uint8_t> payload) {
  std::vector<std::span<const uint8_t>> units;
  size_t zeros = 0, begin = 0;
  for (size_t i = 0; i < payload.size(); ++i) {
    if (payload[i] == 0) {
      ++zeros;
      continue;
    }
    if (payload[i] == 1 && zeros >= 2) {
      if (begin)
        units.push_back(payload.subspan(begin, i - zeros - begin));
      begin = i + 1;
    }
    zeros = 0;
  }
  CHECK(begin && begin < payload.size());
  units.push_back(payload.subspan(begin, payload.size() - begin - zeros));
  return units;
}

int picture_type(CMSampleBufferRef buffer, bool hevc,
                 std::span<const std::span<const uint8_t>> expected = {}) {
  auto block = CMSampleBufferGetDataBuffer(buffer);
  const auto size = CMBlockBufferGetDataLength(block);
  int picture = -1;
  size_t count = 0;
  for (size_t offset = 0; offset < size;) {
    uint32_t length = 0;
    CHECK_LE(sizeof(length), size - offset);
    CHECK_EQ(CMBlockBufferCopyDataBytes(block, offset, sizeof(length), &length), noErr);
    offset += sizeof(length);
    length = CFSwapInt32BigToHost(length);
    CHECK_GT(length, hevc ? 2u : 1u);
    CHECK_LE(length, size - offset);
    uint8_t header;
    CHECK_EQ(CMBlockBufferCopyDataBytes(block, offset, 1, &header), noErr);
    if (!expected.empty()) {
      CHECK(count < expected.size());
      const auto nal = expected[count];
      CHECK_EQ(length, nal.size());
      std::vector<uint8_t> actual(length);
      CHECK_EQ(CMBlockBufferCopyDataBytes(block, offset, length, actual.data()), noErr);
      CHECK(std::ranges::equal(actual, nal));
    }
    ++count;
    const int type = hevc ? ((header >> 1) & 63) : (header & 31);
    if (hevc ? type < 32 : type == 1 || type == 5) {
      CHECK(picture == -1 || picture == type);
      picture = type;
    }
    offset += length;
  }
  CHECK(expected.empty() || count == expected.size());
  CHECK(picture >= 0);
  return picture;
}

void test_nal_video(NSData *bytes, bool hevc) {
  auto reader = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  auto loaded = tracks(reader);
  CHECK_EQ(loaded.count, 2u);
  auto video_info = await<METrackInfo *>(
      [&](auto completion) { [loaded[0] loadTrackInfoWithCompletionHandler:completion]; });
  CHECK(video_info && std::abs(video_info.nominalFrameRate - 25.0) < 0.001);
  auto cursor = first(loaded[0]);
  auto format = cursor.currentSampleFormatDescription;
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(format),
           hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264);
  const auto size = CMVideoFormatDescriptionGetDimensions(format);
  CHECK_EQ(size.width, 160);
  CHECK_EQ(size.height, 96);
  const auto ratio = CMVideoFormatDescriptionGetPresentationDimensions(format, true, false);
  CHECK(std::abs(ratio.width / ratio.height - (160.0 * 4 / (96 * 3))) < 0.001);
  if (hevc) {
    auto check_extension = [&](CFStringRef key, CFStringRef expected) {
      const auto value = CMFormatDescriptionGetExtension(format, key);
      CHECK(value && CFEqual(value, expected));
    };
    check_extension(kCMFormatDescriptionExtension_ColorPrimaries,
                    kCMFormatDescriptionColorPrimaries_ITU_R_2020);
    check_extension(kCMFormatDescriptionExtension_TransferFunction,
                    kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG);
    check_extension(kCMFormatDescriptionExtension_YCbCrMatrix,
                    kCMFormatDescriptionYCbCrMatrix_ITU_R_2020);
    int bits = 0;
    const auto depth =
        CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_BitsPerComponent);
    CHECK(depth && CFNumberGetValue(static_cast<CFNumberRef>(depth), kCFNumberIntType, &bits));
    CHECK_EQ(bits, 10);
  }
  size_t config_count = 0;
  int nal_size = 0;
  const auto config_status = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                                        format, 0, nullptr, nullptr, &config_count, &nal_size)
                                  : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                                        format, 0, nullptr, nullptr, &config_count, &nal_size);
  CHECK_EQ(config_status, noErr);
  CHECK_EQ(config_count, hevc ? 3u : 2u);
  CHECK_EQ(nal_size, 4);
  auto audio = first(loaded[1]);
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(audio.currentSampleFormatDescription),
           kAudioFormatLinearPCM);
  const auto *audio_format =
      CMAudioFormatDescriptionGetStreamBasicDescription(audio.currentSampleFormatDescription);
  CHECK(audio_format);
  CHECK_EQ(audio_format->mChannelsPerFrame, 2u);
  const auto audio_start = audio.presentationTimeStamp;
  CHECK_EQ(step(audio, 1024), 1024);
  CHECK_EQ(
      CMTimeCompare(audio.presentationTimeStamp, CMTimeAdd(audio_start, CMTimeMake(1024, 48000))),
      0);
  auto pcm = retain_buffer(audio, nil);
  CHECK(pcm);
  CHECK_EQ(CMSampleBufferGetNumSamples(pcm), 1);
  CHECK_EQ(CMSampleBufferGetDuration(pcm).timescale, audio.currentSampleDuration.timescale);
  CHECK_EQ(CMTimeCompare(CMSampleBufferGetDuration(pcm), CMTimeMake(1, 48000)), 0);
  CFRelease(pcm);

  const auto pes_payload = fixture_first_video_pes_payload(bytes);
  const auto first_units = fixture_nal_units(pes_payload);
  bool reordered = false, non_reference = false, later_access = false, leading = false;
  CMTime previous_pts = kCMTimeInvalid, previous_dts = kCMTimeInvalid;
  for (size_t i = 0; i < 12; ++i) {
    auto sample = retain_buffer(cursor, nil);
    CHECK(sample);
    const auto type = i == 0 ? picture_type(sample, hevc, first_units) : picture_type(sample, hevc);
    const bool irap = hevc ? (type >= 16 && type <= 21) : type == 5;
    const bool cra = hevc && type == 21;
    const auto sync = cursor.syncInfo;
    const auto dependency = cursor.dependencyInfo;
    CHECK_EQ(bool(sync.sampleIsFullSync), irap && (!cra || i == 0));
    CHECK_EQ(bool(sync.sampleIsPartialSync), cra && i != 0);
    CHECK_EQ(bool(dependency.sampleDependsOnOthers), !irap);
    const auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    CHECK(attachments && CFArrayGetCount(attachments) == 1);
    const auto dictionary = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
    CHECK_EQ(CFDictionaryGetValue(dictionary, kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue,
             !sync.sampleIsFullSync);
    CHECK_EQ(CFDictionaryGetValue(dictionary, kCMSampleAttachmentKey_PartialSync) == kCFBooleanTrue,
             bool(sync.sampleIsPartialSync));
    if (i == 0)
      CHECK(irap);
    else {
      later_access |= irap;
      leading |= hevc && (type == 8 || type == 9);
      reordered |= CMTimeCompare(cursor.presentationTimeStamp, previous_pts) < 0;
      CHECK_EQ(
          CMTimeCompare(CMTimeSubtract(cursor.decodeTimeStamp, previous_dts), CMTimeMake(1, 25)),
          0);
    }
    non_reference |= dependency.sampleIndicatesWhetherItHasDependentSamples &&
                     !dependency.sampleHasDependentSamples;
    CHECK_EQ(
        CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), cursor.presentationTimeStamp),
        0);
    CHECK_EQ(CMTimeCompare(CMSampleBufferGetDecodeTimeStamp(sample), cursor.decodeTimeStamp), 0);
    CHECK_EQ(CMTimeCompare(CMSampleBufferGetDuration(sample), CMTimeMake(1, 25)), 0);
    previous_pts = cursor.presentationTimeStamp;
    previous_dts = cursor.decodeTimeStamp;
    CFRelease(sample);
    CHECK_EQ(step(cursor, 1), i == 11 ? 0 : 1);
  }
  CHECK(reordered && non_reference && later_access);
  CHECK_EQ(leading, hevc);
}

void test_ts_service_selection(NSData *bytes) {
  auto reader = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  auto readers = tracks(reader);
  CHECK_EQ(readers.count, 2u);
  const auto video = first(readers[0]);
  const auto dimensions =
      CMVideoFormatDescriptionGetDimensions(video.currentSampleFormatDescription);
  CHECK_EQ(dimensions.width, 320);
  CHECK_EQ(dimensions.height, 180);
  auto buffer = retain_buffer(video, last(readers[0]));
  CHECK_EQ(CMSampleBufferGetNumSamples(buffer), 15);
  CFRelease(buffer);
}

void test_video_loss(NSData *bytes) {
  auto reader = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  auto loaded = tracks(reader);
  CHECK_EQ(loaded.count, 2u);
  auto video = loaded[0];
  auto head = first(video);
  id<MESampleCursor> recovered = [head copyWithZone:nullptr];
  CHECK_EQ(step(recovered, 6), 6);
  CHECK(recovered.syncInfo.sampleIsFullSync && !recovered.dependencyInfo.sampleDependsOnOthers);
  CHECK(CMFormatDescriptionEqual(head.currentSampleFormatDescription,
                                 recovered.currentSampleFormatDescription));
  CHECK_EQ(CMTimeCompare(recovered.presentationTimeStamp, CMTimeMake(45120, 90000)), 0);
  auto buffer = retain_buffer(head, last(video));
  CHECK(buffer);
  CHECK_EQ(CMSampleBufferGetNumSamples(buffer), 12);
  for (int64_t i = 0; i < 12; ++i) {
    CMSampleTimingInfo timing;
    CHECK_EQ(CMSampleBufferGetSampleTimingInfo(buffer, i, &timing), noErr);
    const auto pts = CMTimeMake(1920 + (i + (i >= 6 ? 6 : 0)) * 3600, 90000);
    CHECK_EQ(CMTimeCompare(timing.presentationTimeStamp, pts), 0);
    CHECK_EQ(CMTimeCompare(timing.decodeTimeStamp, pts), 0);
    CHECK_EQ(CMTimeCompare(timing.duration, CMTimeMake(3600, 90000)), 0);
  }
  CFRelease(buffer);
  auto audio = first(loaded[1]);
  CHECK_EQ(CMTimeCompare(audio.presentationTimeStamp, kCMTimeZero), 0);
  CHECK_EQ(step(audio, INT64_MAX), 35 * 1024 - 1);
  CHECK_EQ(CMTimeCompare(audio.presentationTimeStamp, CMTimeMake(35 * 1024 - 1, 48000)), 0);
  auto info = await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; });
  CHECK_EQ(CMTimeCompare(info.duration, CMTimeMake(35 * 1920, 90000)), 0);
}

void test_reject_clock_reset(NSData *bytes) {
  auto reader = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  NSError *error = nil;
  auto loaded = await<NSArray<id<METrackReader>> *>(
      [&](auto completion) { [reader loadTrackReadersWithCompletionHandler:completion]; }, &error);
  CHECK(!loaded);
  check_error(error, MEErrorUnsupportedFeature);
  check_reason(error, @"unsupported");
}

void test_video_format_switch(NSData *bytes, bool changes_resolution, bool changes_fields = false,
                              bool changes_pid = false) {
  const int64_t format_sample_count = changes_resolution ? 12 : 6;
  // FFmpeg emits two buffered pictures from the retired PID after the new GOP.
  const int64_t first_format_samples = changes_pid ? 10 : format_sample_count;
  auto reader = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  auto loaded = tracks(reader);
  auto video = loaded[0];
  auto info = await<METrackInfo *>(
      [&](auto completion) { [video loadTrackInfoWithCompletionHandler:completion]; });
  CHECK_EQ(info.formatDescriptions.count, 2u);
  auto start = first(video);
  auto end = last(video);
  CHECK(!CMFormatDescriptionEqual(start.currentSampleFormatDescription,
                                  end.currentSampleFormatDescription));
  auto before = retain_buffer(start, end);
  CHECK_EQ(CMSampleBufferGetNumSamples(before), first_format_samples);
  CHECK(CMFormatDescriptionEqual(CMSampleBufferGetFormatDescription(before),
                                 start.currentSampleFormatDescription));
  CFRelease(before);
  CHECK_EQ(step(start, first_format_samples), first_format_samples);
  if (changes_resolution) {
    auto head = first(video);
    const auto first_dimensions =
        CMVideoFormatDescriptionGetDimensions(head.currentSampleFormatDescription);
    const auto next_dimensions =
        CMVideoFormatDescriptionGetDimensions(start.currentSampleFormatDescription);
    CHECK_EQ(first_dimensions.width, 160);
    CHECK_EQ(first_dimensions.height, 96);
    CHECK_EQ(next_dimensions.width, 192);
    CHECK_EQ(next_dimensions.height, 112);
    CHECK(start.syncInfo.sampleIsFullSync && !start.dependencyInfo.sampleDependsOnOthers);
    if (changes_fields) {
      const auto head_field = CMFormatDescriptionGetExtension(
          head.currentSampleFormatDescription, kCMFormatDescriptionExtension_FieldDetail);
      const auto next_field = CMFormatDescriptionGetExtension(
          start.currentSampleFormatDescription, kCMFormatDescriptionExtension_FieldDetail);
      CHECK(head_field && CFEqual(head_field, kCMFormatDescriptionFieldDetail_TemporalTopFirst));
      CHECK(next_field && CFEqual(next_field, kCMFormatDescriptionFieldDetail_TemporalBottomFirst));
    }
    const int64_t change_time = changes_pid ? 704 : 512;
    CHECK_EQ(CMTimeCompare(start.presentationTimeStamp, CMTimeMake(change_time * 48 + 1024, 48000)),
             0);
    CHECK_EQ(CMTimeCompare(CMTimeSubtract(start.presentationTimeStamp, head.presentationTimeStamp),
                           CMTimeMake(change_time, 1000)),
             0);
    auto audio = first(loaded[1]);
    CHECK_EQ(CMTimeCompare(audio.presentationTimeStamp, kCMTimeZero), 0);
    if (changes_pid) {
      constexpr int64_t gap_frames = 9216;
      auto silence = at(loaded[1], CMTimeMake(512, 1000));
      auto before_resume = at(loaded[1], CMTimeMake(704 * 48 - 1, 48000));
      CHECK_EQ(CMTimeCompare(silence.presentationTimeStamp, CMTimeMake(512, 1000)), 0);
      auto buffer = retain_buffer(silence, before_resume);
      CHECK_EQ(CMSampleBufferGetNumSamples(buffer), gap_frames);
      std::vector<uint8_t> pcm(CMSampleBufferGetTotalSampleSize(buffer));
      CHECK_EQ(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(buffer), 0, pcm.size(),
                                          pcm.data()),
               noErr);
      CHECK(std::ranges::all_of(pcm, [](auto byte) { return byte == 0; }));
      CFRelease(buffer);
      CHECK_EQ(step(before_resume, 1), 1);
      CHECK_EQ(CMTimeCompare(before_resume.presentationTimeStamp, CMTimeMake(704, 1000)), 0);
      CHECK_EQ(step(audio, INT64_MAX), 48 * 1024 + gap_frames - 1);
    } else {
      CHECK_EQ(step(audio, INT64_MAX), 48 * 1024 - 1);
    }
    auto by_time = at(video, start.presentationTimeStamp);
    CHECK_EQ(CMTimeCompare(by_time.decodeTimeStamp, start.decodeTimeStamp), 0);
    CHECK(CMFormatDescriptionEqual(by_time.currentSampleFormatDescription,
                                   start.currentSampleFormatDescription));
  }
  auto after = retain_buffer(start, end);
  CHECK_EQ(CMSampleBufferGetNumSamples(after), format_sample_count);
  CHECK(CMFormatDescriptionEqual(CMSampleBufferGetFormatDescription(after),
                                 end.currentSampleFormatDescription));
  CFRelease(after);
}

void test_hevc_bla_suppresses_rasl(NSData *bytes) {
  const auto offsets = fixture_pes_offsets(bytes, 0x100);
  CHECK_EQ(offsets.size(), 12u);
  NSMutableData *spliced = [bytes mutableCopy];
  auto *data = static_cast<uint8_t *>(spliced.mutableBytes);
  size_t zeros = 0, replaced = 0;
  bool nal_header = false;
  // Replace the second GOP's CRA with BLA_W_LP, preserving its leading RASL.
  for (size_t offset = offsets[4]; offset < offsets[5]; offset += 188) {
    auto *packet = data + offset;
    if (((packet[1] & 31) << 8 | packet[2]) != 0x100 || !(packet[3] & 0x10))
      continue;
    const size_t start = packet[3] & 0x20 ? 5 + packet[4] : 4;
    CHECK_LE(start, 188u);
    for (size_t i = start; i < 188; ++i) {
      auto &byte = packet[i];
      if (nal_header && ((byte >> 1) & 63) == 21) {
        byte = (byte & 0x81) | (16 << 1);
        ++replaced;
      }
      nal_header = byte == 1 && zeros >= 2;
      zeros = byte == 0 ? zeros + 1 : 0;
    }
  }
  CHECK_EQ(replaced, 1u);

  auto reader = open([[TestByteSource alloc] initWithBytes:spliced mode:ReadMode::inline_read]);
  auto video = tracks(reader)[0];
  auto start = first(video);
  auto samples = retain_buffer(start, last(video));
  CHECK_EQ(CMSampleBufferGetNumSamples(samples), 10);
  CFRelease(samples);

  CHECK_EQ(step(start, 4), 4);
  CHECK(start.syncInfo.sampleIsFullSync);
  auto bla = retain_buffer(start, nil);
  CHECK_EQ(picture_type(bla, true), 16);
  CFRelease(bla);
}

void test_hevc_pps_temporal_id(NSData *bytes) {
  using namespace kirino::media_reader;
  const auto first = fixture_first_video_pes_payload(bytes);
  const auto units = fixture_nal_units(first);
  const auto pps =
      std::ranges::find_if(units, [](const auto nal) { return ((nal[0] >> 1) & 63) == 34; });
  CHECK(pps != units.end() && pps->size() > 2);
  auto repeated = first;
  auto &header = repeated[pps->data() - first.data() + 1];
  CHECK_EQ(header & 7, 1);
  header = (header & 0xf8) | 4;

  const auto convert = [](const auto &unit, auto &payload) {
    AnnexBVideo video(KIRINO_CODEC_HEVC);
    Sample sample{};
    CMFormatDescriptionRef format = nullptr;
    CHECK_EQ(video.convert({}, unit, 0, max_recording_read_bytes, sample, payload, &format, false,
                           false),
             KIRINO_OK);
    CHECK(format);
    return format;
  };
  std::vector<uint8_t> original_payload, repeated_payload;
  const auto original_format = convert(first, original_payload);
  const auto repeated_format = convert(repeated, repeated_payload);
  const auto same_format = CMFormatDescriptionEqual(original_format, repeated_format);
  CFRelease(original_format);
  CFRelease(repeated_format);
  CHECK(same_format);
  CHECK(original_payload != repeated_payload);
}

void test_avc_active_parameter_sets(NSData *bytes) {
  auto reader = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  auto video = tracks(reader)[0];
  auto start = first(video);
  const auto format = start.currentSampleFormatDescription;
  const auto dimensions = CMVideoFormatDescriptionGetDimensions(format);
  CHECK_EQ(dimensions.width, 160);
  CHECK_EQ(dimensions.height, 96);
  size_t parameter_count = 0;
  CHECK_EQ(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, nullptr, nullptr,
                                                              &parameter_count, nullptr),
           noErr);
  CHECK_EQ(parameter_count, 2u);
  auto samples = retain_buffer(start, last(video));
  CHECK_EQ(CMSampleBufferGetNumSamples(samples), 12);
  CFRelease(samples);
}

void test_hevc_cra_start(NSData *bytes) {
  const auto offsets = fixture_pes_offsets(bytes, 0x100);
  CHECK_EQ(offsets.size(), 12u);
  NSMutableData *trimmed = [bytes mutableCopy];
  auto *data = static_cast<uint8_t *>(trimmed.mutableBytes);
  for (size_t offset = offsets[0]; offset < offsets[4]; offset += 188) {
    auto *packet = data + offset;
    if (((packet[1] & 31) << 8 | packet[2]) != 0x100)
      continue;
    std::fill_n(packet, 188, 0xff);
    constexpr uint8_t null_packet[] = {0x47, 0x1f, 0xff, 0x10};
    std::ranges::copy(null_packet, packet);
  }

  auto reader = open([[TestByteSource alloc] initWithBytes:trimmed mode:ReadMode::inline_read]);
  auto video = tracks(reader)[0];
  auto cursor = first(video);
  CHECK(cursor.syncInfo.sampleIsFullSync && !cursor.syncInfo.sampleIsPartialSync);
  const auto start_pts = cursor.presentationTimeStamp;
  auto first_buffer = retain_buffer(cursor, nil);
  CHECK_EQ(picture_type(first_buffer, true), 21);
  CFRelease(first_buffer);
  auto samples = retain_buffer(cursor, last(video));
  CHECK_EQ(CMSampleBufferGetNumSamples(samples), 6);
  CFRelease(samples);
  CHECK_EQ(CMTimeCompare(at(video, kCMTimeZero).presentationTimeStamp, start_pts), 0);

  using namespace kirino::media_reader;
  auto source = [[TestByteSource alloc] initWithBytes:trimmed mode:ReadMode::inline_read];
  ReaderSession session((MEByteSource *)source, trimmed.length);
  const auto same = await<BOOL>([&](auto completion) {
    session.perform(^(ReadOperation &operation) {
      const auto replay = operation.load({.byte_offset = 0});
      const auto matches = replay.window && replay.window->begins_recording &&
                           replay.window->recording->track(TrackKind::video).sample_count() == 6;
      completion(matches, replay.error);
    });
  });
  CHECK(same);
}

enum class MMTFixture {
  audio_format_change,
  replaced_audio_track,
  audio_timestamp_jitter,
  audio_timestamp_overlap,
  sticky_mix,
  refreshed_mix,
  default_mix,
  terminal_video_next_dts
};

NSData *mmt_pcm_fixture(MMTFixture variant = MMTFixture::audio_format_change,
                        uint64_t *replay_offset = nullptr) {
  using Bytes = std::vector<uint8_t>;
  Bytes wire;
  const bool positioned_mix = variant == MMTFixture::sticky_mix ||
                              variant == MMTFixture::refreshed_mix ||
                              variant == MMTFixture::default_mix;
  const auto append_null_tlv = [&] {
    constexpr uint16_t size = 16 * 1024;
    wire.insert(wire.end(), {0x7f, 0xff, uint8_t(size >> 8), uint8_t(size)});
    wire.resize(wire.size() + size, 0xff);
  };
  const auto append = [&wire](const Bytes &part) {
    wire.insert(wire.end(), part.begin(), part.end());
  };
  for (uint32_t mpu = 1; mpu <= 4; ++mpu) {
    if (positioned_mix && mpu == 3) {
      for (size_t i = 0; i < 256; ++i)
        append_null_tlv();
      *replay_offset = uint64_t(wire.size()) + 4 * 1024 * 1024;
    }
    const bool replace_track = variant == MMTFixture::replaced_audio_track;
    if (replace_track && mpu == 3) {
      for (size_t i = 0; i < 1024; ++i)
        append({0x7f, 0xff, 0, 0});
    }
    const uint16_t main_id = replace_track && mpu >= 3 ? 0xf311 : 0xf310;
    Bytes video_descriptors, audio_descriptors, secondary_descriptors;
    mmt_fixture::descriptor(video_descriptors, 0x8011, {0, 0});
    mmt_fixture::descriptor(audio_descriptors, 0x8011, {1, 0x10});
    mmt_fixture::descriptor(audio_descriptors, 0x8014,
                            {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
    mmt_fixture::descriptor(secondary_descriptors, 0x8011, {1, 0x11});
    mmt_fixture::descriptor(secondary_descriptors, 0x8014,
                            {0xf3, 3, 1, 0x11, 0x11, 0xff, 0x1f, 'e', 'n', 'g'});
    const uint64_t anchor = uint64_t(99 + mpu) << 32;
    constexpr uint64_t ntp_second = uint64_t(1) << 32;
    const bool jitter = variant == MMTFixture::audio_timestamp_jitter;
    const bool overlap = variant == MMTFixture::audio_timestamp_overlap;
    const auto audio_anchor = (jitter || overlap) && mpu == 4
                                  ? 102 * ntp_second + (jitter ? 3839 : 3836) * ntp_second / 180000
                                  : anchor;
    const auto audio_timescale = jitter || overlap ? 180000 : 48000;
    const bool terminal_next_dts = variant == MMTFixture::terminal_video_next_dts && mpu == 4;
    mmt_fixture::timing_descriptors(video_descriptors, mpu, 180000, terminal_next_dts ? 2 : 1,
                                    anchor);
    mmt_fixture::timing_descriptors(audio_descriptors, mpu, audio_timescale, 1, audio_anchor);
    mmt_fixture::timing_descriptors(secondary_descriptors, mpu, 48000, 1, anchor);
    Bytes body{0xfc, 2, 0, 101, 0, 0, 3};
    mmt_fixture::asset(body, 0xf300, "hev1", video_descriptors);
    mmt_fixture::asset(body, 0xf30f, "mp4a", secondary_descriptors);
    mmt_fixture::asset(body, main_id, "mp4a", audio_descriptors);
    Bytes table{0x20, uint8_t(replace_track && mpu >= 3 ? 9 : 8)};
    mmt_fixture::append_u16(table, uint16_t(body.size()));
    table.insert(table.end(), body.begin(), body.end());
    append(mmt_evidence_fixture::compressed(
        1, 0x60, mmt_fixture::signalling_mmtp(mpu, 0, mmt_package_fixture::pa(table))));
    const auto video = mmt_live_fixture::valid_wire(mpu, anchor, 1 + (mpu - 1) * 5, mpu == 4,
                                                    hevc_fixture::main10);
    const auto header = 4 + (size_t(video[2]) << 8 | video[3]);
    append(Bytes(video.begin() + header, video.end()));
    const auto secondary = latm_fixture::loas(2);
    append(mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(
               0xf30f, mpu, 100U << 16, true,
               mmt_fixture::mpu_payload(mpu, Bytes(secondary.begin() + 3, secondary.end())))));
    const auto configuration = mpu == 1 && !positioned_mix ? 2 : 13;
    // Non-default surround indices {0,3,0,4,2,7}. The initial AU precedes the first DSE.
    constexpr uint8_t coefficients[]{0xbc, 0x12, 0x34, 0x56, 0xbd, 0x86, 0x22, 0x70};
    constexpr uint8_t later_coefficients[]{0xbc, 0x12, 0x34, 0x56, 0xbd, 0xc6, 0x22, 0x70};
    const bool signal_mix = positioned_mix && variant != MMTFixture::default_mix &&
                            (mpu == 2 || (mpu == 4 && variant == MMTFixture::refreshed_mix));
    const bool reuse_mux = positioned_mix ? mpu == 4 : mpu > (replace_track ? 3 : 2);
    const auto ancillary = !signal_mix ? std::span<const uint8_t>{}
                           : mpu == 4  ? std::span<const uint8_t>(later_coefficients)
                                       : std::span<const uint8_t>(coefficients);
    const auto loas = latm_fixture::loas(configuration, reuse_mux, true, ancillary, positioned_mix);
    append(mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(
               main_id, mpu, 100U << 16, true,
               mmt_fixture::mpu_payload(mpu, Bytes(loas.begin() + 3, loas.end())))));
  }
  if (positioned_mix)
    for (size_t i = 0; i < 256; ++i)
      append_null_tlv();
  return [NSData dataWithBytes:wire.data() length:wire.size()];
}

enum class ServiceOrder { cid, service_number, udp4, udp6, package };

NSData *mmt_service_selection_fixture(ServiceOrder order, bool reverse) {
  using Bytes = std::vector<uint8_t>;

  struct Service {
    uint16_t cid, number;
    bool surround;
  };

  const bool bind_service_numbers = order == ServiceOrder::service_number;
  const bool one_flow = order == ServiceOrder::package;
  const bool udp = one_flow || order == ServiceOrder::udp4 || order == ServiceOrder::udp6;
  const bool lower_number_wins = bind_service_numbers || one_flow;
  // The smaller package/service number and the smaller CID intentionally disagree.
  const Service lower_cid{1, 202, false}, lower_number{9, 101, true};
  std::array services{lower_number_wins ? lower_cid : lower_number,
                      lower_number_wins ? lower_number : lower_cid};
  if (reverse)
    std::ranges::reverse(services);
  Bytes wire;
  const auto append = [&wire](const Bytes &part) {
    wire.insert(wire.end(), part.begin(), part.end());
  };
  const auto packet_offset = [&](const Service &service) {
    return uint16_t(one_flow && service.surround ? 0x100 : 0);
  };
  const auto transmit = [&](const Service &service, bool signalling, const Bytes &payload) {
    if (udp) {
      const bool v6 = order == ServiceOrder::udp6;
      // IPv4 distinguishes source ports. For IPv6 the source address and
      // port disagree, so only address-first endpoint ordering picks the winner.
      const uint16_t port = one_flow ? 1000 : v6 ? 2000 - service.cid : 1000 + service.cid;
      append(mmt_evidence_fixture::ordinary(v6, payload, port, v6 ? uint8_t(service.cid) : 1));
    } else if (signalling) {
      append(mmt_evidence_fixture::compressed(service.cid, 0x60, payload, uint8_t(service.cid)));
    } else {
      append(mmt_fixture::tlv_for_mmtp(service.cid, payload));
    }
  };
  const auto signalling = [&](const Service &service, uint16_t pid, const Bytes &message) {
    transmit(service, true, mmt_fixture::signalling_mmtp(1, 0, message, pid));
  };
  if (one_flow)
    signalling(services[0], 0,
               mmt_package_fixture::package_list(
                   1, {{services[0].number, uint16_t(0x8000 + packet_offset(services[0]))},
                       {services[1].number, uint16_t(0x8000 + packet_offset(services[1]))}}));
  // The initial demux reads a bounded prefix. Make both complete MPTs and
  // (when enabled) the associated MH-SDTs available before the first AU.
  for (const auto &service : services) {
    if (!one_flow)
      signalling(service, 0, mmt_package_fixture::package_list(1, {{service.number, 0x8000}}));
    const auto offset = packet_offset(service);
    if (bind_service_numbers) {
      auto sdt = mmt_fixture::mh_sdt_message();
      sdt[16] = uint8_t(service.number >> 8);
      sdt[17] = uint8_t(service.number);
      mmt_information_fixture::seal(sdt);
      signalling(service, 0xff02, sdt);
    }

    Bytes video_descriptors, primary_descriptors, secondary_descriptors;
    mmt_fixture::descriptor(video_descriptors, 0x8011, {0, 0});
    mmt_fixture::descriptor(primary_descriptors, 0x8011, {1, 0x10});
    mmt_fixture::descriptor(primary_descriptors, 0x8014,
                            {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
    mmt_fixture::descriptor(secondary_descriptors, 0x8011, {1, 0x11});
    mmt_fixture::descriptor(secondary_descriptors, 0x8014,
                            {0xf3, 3, 1, 0x11, 0x11, 0xff, 0x1f, 'e', 'n', 'g'});
    mmt_fixture::timing_descriptors(video_descriptors, 1, 180000);
    mmt_fixture::timing_descriptors(primary_descriptors, 1, 48000);
    mmt_fixture::timing_descriptors(secondary_descriptors, 1, 48000);

    Bytes body{0xfc, 2};
    mmt_fixture::append_u16(body, service.number);
    body.insert(body.end(), {0, 0, 3});
    mmt_fixture::asset(body, 0xf300 + offset, "hev1", video_descriptors);
    mmt_fixture::asset(body, 0xf30f + offset, "mp4a", secondary_descriptors);
    mmt_fixture::asset(body, 0xf310 + offset, "mp4a", primary_descriptors);
    Bytes table{0x20, 8};
    mmt_fixture::append_u16(table, body.size());
    table.insert(table.end(), body.begin(), body.end());
    signalling(service, 0x8000 + offset, mmt_package_fixture::pa(table));
  }

  for (const auto &service : services) {
    const auto elementary = service.surround ? std::span<const uint8_t>(hevc_fixture::main10)
                                             : std::span<const uint8_t>(hevc_fixture::main);
    auto video = mmt_live_fixture::valid_wire(1, uint64_t(100) << 32, 1, true, elementary);
    for (size_t at = 4 + (size_t(video[2]) << 8 | video[3]); at < video.size();) {
      const auto end = at + 4 + (size_t(video[at + 2]) << 8 | video[at + 3]);
      if (video[at + 1] == 3) {
        Bytes payload(video.begin() + at + 7, video.begin() + end);
        const auto pid = 0xf300 + packet_offset(service);
        payload[2] = uint8_t(pid >> 8);
        payload[3] = uint8_t(pid);
        transmit(service, false, payload);
      } else {
        append(Bytes(video.begin() + at, video.begin() + end));
      }
      at = end;
    }
    const auto audio = [&](uint16_t pid, unsigned configuration) {
      const auto loas = latm_fixture::loas(configuration);
      transmit(service, false,
               mmt_fixture::mmtp_packet(
                   pid + packet_offset(service), 1, 100U << 16, true,
                   mmt_fixture::mpu_payload(1, Bytes(loas.begin() + 3, loas.end()))));
    };
    audio(0xf30f, service.surround ? 2 : 13);
    audio(0xf310, service.surround ? 13 : 2);
  }
  return [NSData dataWithBytes:wire.data() length:wire.size()];
}

void test_mmt_service_selection() {
  const auto check_selection = [](NSData *bytes, bool surround) {
    auto *source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
    auto readers = tracks(open(source));
    CHECK_EQ(readers.count, 2u);
    auto video = first(readers[0]);
    CHECK_EQ(CMFormatDescriptionGetMediaSubType(video.currentSampleFormatDescription),
             kCMVideoCodecType_HEVC);
    const auto depth = CMFormatDescriptionGetExtension(
        video.currentSampleFormatDescription, kCMFormatDescriptionExtension_BitsPerComponent);
    int bits = 0;
    CHECK(depth && CFNumberGetValue(static_cast<CFNumberRef>(depth), kCFNumberIntType, &bits));
    CHECK_EQ(bits, surround ? 10 : 8);

    auto audio = first(readers[1]);
    auto format = audio.currentSampleFormatDescription;
    CHECK_EQ(CMFormatDescriptionGetMediaSubType(format), kAudioFormatLinearPCM);
    const auto asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format);
    CHECK(asbd);
    CHECK_EQ(asbd->mChannelsPerFrame, surround ? 6u : 2u);
    CHECK_EQ(CMTimeCompare(video.presentationTimeStamp, audio.presentationTimeStamp), 0);
    for (auto cursor : {video, audio}) {
      auto buffer = retain_buffer(cursor, nil);
      CHECK(buffer);
      CHECK_EQ(CMSampleBufferGetNumSamples(buffer), 1);
      CHECK_GT(CMSampleBufferGetTotalSampleSize(buffer), 0u);
      CFRelease(buffer);
    }
  };
  for (const auto order : {ServiceOrder::cid, ServiceOrder::service_number, ServiceOrder::udp4,
                           ServiceOrder::udp6, ServiceOrder::package}) {
    for (const bool reverse : {false, true}) {
      const bool surround = order == ServiceOrder::service_number || order == ServiceOrder::package;
      check_selection(mmt_service_selection_fixture(order, reverse), surround);
    }
  }
  NSMutableData *prefixed = [NSMutableData dataWithLength:34];
  [prefixed appendData:mmt_service_selection_fixture(ServiceOrder::service_number, false)];
  check_selection(prefixed, true);
}

void test_mmt_selected_audio_track() {
  auto *source =
      [[TestByteSource alloc] initWithBytes:mmt_pcm_fixture(MMTFixture::replaced_audio_track)
                                       mode:ReadMode::inline_read];
  auto reader = open(source);
  NSError *error = nil;
  auto readers = await<NSArray<id<METrackReader>> *>(
      [&](auto completion) { [reader loadTrackReadersWithCompletionHandler:completion]; }, &error);
  CHECK(!readers);
  check_error(error, MEErrorUnsupportedFeature);
}

void test_mmt_fractional_audio_timestamps() {
  auto *source =
      [[TestByteSource alloc] initWithBytes:mmt_pcm_fixture(MMTFixture::audio_timestamp_jitter)
                                       mode:ReadMode::inline_read];
  auto audio = tracks(open(source))[1];
  auto cursor = at(audio, CMTimeMake(2, 1));
  CHECK_EQ(step(cursor, 1023), 1023);
  const auto before = cursor.presentationTimeStamp;
  const auto expected = CMTimeAdd(before, cursor.currentSampleDuration);
  CHECK_EQ(step(cursor, 1), 1);
  CHECK(CMTimeCompare(before, cursor.presentationTimeStamp) < 0);
  CHECK(CMTimeCompare(cursor.presentationTimeStamp, expected) < 0);
}

void test_mmt_audio_timestamp_overlap() {
  auto source =
      [[TestByteSource alloc] initWithBytes:mmt_pcm_fixture(MMTFixture::audio_timestamp_overlap)
                                       mode:ReadMode::inline_read];
  auto audio = tracks(open(source))[1];
  auto begin = at(audio, CMTimeMake(2, 1));
  auto end = (id<MESampleCursor>)[begin copyWithZone:nil];
  CHECK_EQ(step(end, 1023), 1023);
  CHECK_EQ(CMTimeCompare(end.presentationTimeStamp, CMTimeMake(2 * 180000 + 3836, 180000)), 0);
  auto buffer = retain_buffer(begin, end);
  CHECK_EQ(CMSampleBufferGetNumSamples(buffer), 1024);
  CFRelease(buffer);
}

void test_mmt_positioned_mix() {
  using namespace kirino::media_reader;
  std::vector<uint8_t> signalled_pcm;
  for (const auto variant :
       {MMTFixture::sticky_mix, MMTFixture::refreshed_mix, MMTFixture::default_mix}) {
    uint64_t offset = 0;
    NSMutableData *bytes = [mmt_pcm_fixture(variant, &offset) mutableCopy];
    auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
    ReaderSession session((MEByteSource *)source, int64_t(bytes.length));
    auto done = dispatch_semaphore_create(0);
    __block WindowLoad head, positioned;
    session.perform(^(ReadOperation &operation) {
      head = operation.head();
      if (head.window)
        positioned = operation.load({.byte_offset = offset, .read_through_end = true});
      dispatch_semaphore_signal(done);
    });
    CHECK_EQ(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)), 0);
    CHECK(head.window && !head.error);
    const auto &reference = head.window->recording->track(TrackKind::audio);
    CHECK_EQ(reference.sample_count(), 4096);
    CHECK(positioned.window && !positioned.error);
    const auto &audio = positioned.window->recording->track(TrackKind::audio);
    CHECK_EQ(audio.sample_count(), 2048);
    CHECK_EQ(CMTimeCompare(audio.timestamp(0, true), CMTimeMake(2, 1)), 0);
    CHECK_EQ(CMTimeCompare(audio.timestamp(1024, true), CMTimeMake(3, 1)), 0);
    const auto continuous = reference.sample_block(3072).bytes();
    CHECK(std::ranges::equal(audio.sample_block(1024).bytes(), continuous));
    std::vector<float> pcm(6 * 1024);
    CHECK_EQ(continuous.size(), pcm.size() * sizeof(float));
    std::memcpy(pcm.data(), continuous.data(), continuous.size());
    CHECK(std::ranges::any_of(pcm, [](float value) { return std::abs(value) > 0.000001f; }));
    if (variant == MMTFixture::sticky_mix)
      signalled_pcm.assign(continuous.begin(), continuous.end());
    else
      CHECK(!std::ranges::equal(signalled_pcm, continuous));

    const auto *data = static_cast<const uint8_t *>(bytes.bytes);
    input_test::Source unseeded(input_test::Bytes(data, data + bytes.length));
    unseeded.seekable = true;
    auto replay = open_recording_window(
        unseeded.callbacks(),
        {.identity = head.window->identity, .byte_offset = offset, .read_through_end = true});
    if (variant == MMTFixture::refreshed_mix) {
      CHECK_EQ(replay.status, KIRINO_OK);
      const auto &recovered = replay.recording->track(TrackKind::audio);
      CHECK_EQ(recovered.sample_count(), 1024);
      CHECK_EQ(CMTimeCompare(recovered.timestamp(0, true), CMTimeMake(3, 1)), 0);
    } else {
      CHECK_EQ(replay.status, KIRINO_UNSUPPORTED);
      CHECK(!replay.recording);
    }

    if (variant == MMTFixture::sticky_mix) {
      auto *prefix = static_cast<uint8_t *>(bytes.mutableBytes);
      prefix[0] ^= 1;
      NSError *error = nil;
      const auto loaded = await<BOOL>(
          [&](auto completion) {
            session.perform(^(ReadOperation &operation) {
              const auto result = operation.load({.byte_offset = offset, .read_through_end = true});
              completion(result.window != nullptr, result.error);
            });
          },
          &error);
      CHECK(!loaded);
      check_reason(error, @"source-changed");
    }
  }
}

void test_format_selection(NSData *ts) {
  auto open_format = [](NSData *data, KirinoMediaReaderFormat format) {
    auto *source = [[TestByteSource alloc] initWithBytes:data mode:ReadMode::inline_read];
    NSError *error = nil;
    auto reader = KirinoCreateMediaReader((MEByteSource *)source, format, &error);
    CHECK(reader && !error);
    return reader;
  };
  auto reject = [&](NSData *data, KirinoMediaReaderFormat format) {
    auto reader = open_format(data, format);
    NSError *error = nil;
    CHECK(!await<MEFileInfo *>(
        [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &error));
    check_error(error, MEErrorUnsupportedFeature);
    check_reason(error, @"unsupported");
  };
  auto *source = [[TestByteSource alloc] initWithBytes:ts mode:ReadMode::inline_read];
  NSError *error = nil;
  CHECK(!KirinoCreateMediaReader((MEByteSource *)source, static_cast<KirinoMediaReaderFormat>(99),
                                 &error));
  check_error(error, MEErrorInvalidParameter);
  CHECK_EQ(source.bytesRead, 0u);

  NSData *mmt = mmt_pcm_fixture();
  reject(mmt, KirinoMediaReaderFormatTransportStream);
  for (auto format : {KirinoMediaReaderFormatMMT, KirinoMediaReaderFormatAutomatic}) {
    auto readers = tracks(open_format(mmt, format));
    CHECK_EQ(readers.count, 2u);
    CHECK_EQ(CMFormatDescriptionGetMediaSubType(first(readers[0]).currentSampleFormatDescription),
             kCMVideoCodecType_HEVC);
    auto audio = at(readers[1], CMTimeMake(1, 1));
    CHECK_EQ(CMFormatDescriptionGetMediaSubType(audio.currentSampleFormatDescription),
             kAudioFormatLinearPCM);
  }

  CHECK_EQ(ts.length % 188, 0u);
  for (size_t stride : {188, 192, 204}) {
    auto *bytes = [NSMutableData data];
    for (size_t i = 0; i < ts.length; i += 188) {
      if (stride == 192)
        [bytes increaseLengthBy:4];
      [bytes appendBytes:static_cast<const uint8_t *>(ts.bytes) + i length:188];
      if (stride == 204)
        [bytes increaseLengthBy:16];
    }
    reject(bytes, KirinoMediaReaderFormatMMT);
    for (auto format : {KirinoMediaReaderFormatTransportStream, KirinoMediaReaderFormatAutomatic}) {
      auto readers = tracks(open_format(bytes, format));
      CHECK(readers.count > 0);
      CHECK(first(readers[0]).currentSampleFormatDescription);
    }
  }
}

void test_mmt_pcm() {
  auto *source = [[TestByteSource alloc] initWithBytes:mmt_pcm_fixture()
                                                  mode:ReadMode::inline_read];
  auto readers = tracks(open(source));
  CHECK_EQ(readers.count, 2u);
  const auto video = first(readers[0]);
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(video.currentSampleFormatDescription),
           kCMVideoCodecType_HEVC);
  CHECK_EQ(CMTimeCompare(video.currentSampleDuration, CMTimeMake(1, 1)), 0);
  auto last_video = last(readers[0]);
  CHECK(CMTIME_IS_INDEFINITE(last_video.currentSampleDuration));
  auto tail = retain_buffer(last_video, nil);
  CHECK(tail);
  CFRelease(tail);

  auto audio = readers[1];
  auto begin = first(audio);
  auto second_block = at(audio, CMTimeMake(1, 1));
  auto final_frame = last(audio);
  const auto channels = [](id<MESampleCursor> cursor) {
    auto format = cursor.currentSampleFormatDescription;
    CHECK_EQ(CMFormatDescriptionGetMediaSubType(format), kAudioFormatLinearPCM);
    return CMAudioFormatDescriptionGetStreamBasicDescription(format)->mChannelsPerFrame;
  };
  CHECK_EQ(channels(begin), 2u);
  CHECK_EQ(channels(second_block), 6u);
  CHECK_EQ(CMTimeCompare(final_frame.presentationTimeStamp, CMTimeMake(145023, 48000)), 0);

  id<MESampleCursor> stereo_last = [begin copyWithZone:nil];
  CHECK_EQ(step(stereo_last, 1023), 1023);
  CHECK_EQ(CMTimeCompare(stereo_last.presentationTimeStamp, CMTimeMake(1023, 48000)), 0);
  auto one = retain_buffer(stereo_last, nil);
  CHECK(one);
  CHECK_EQ(CMSampleBufferGetNumSamples(one), 1);
  CHECK_EQ(CMSampleBufferGetTotalSampleSize(one), 8u);
  CHECK_EQ(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(one), CMTimeMake(1023, 48000)), 0);
  CFRelease(one);
  CHECK_EQ(step(stereo_last, 1, true), 1);
  CHECK_EQ(CMTimeCompare(stereo_last.presentationTimeStamp, CMTimeMake(1, 1)), 0);

  auto clipped = retain_buffer(begin, final_frame);
  CHECK(clipped);
  CHECK_EQ(CMSampleBufferGetNumSamples(clipped), 1024);
  CHECK_EQ(CMSampleBufferGetTotalSampleSize(clipped), 8192u);
  CFRelease(clipped);

  auto inside = at(audio, CMTimeMake(49022, 48000));
  CHECK_EQ(CMTimeCompare(inside.presentationTimeStamp, CMTimeMake(49022, 48000)), 0);
  id<MESampleCursor> end = [inside copyWithZone:nil];
  CHECK_EQ(step(end, 3), 3);
  auto crossing = retain_buffer(inside, end);
  CHECK(crossing);
  CHECK_EQ(CMSampleBufferGetNumSamples(crossing), 4);
  CHECK_EQ(CMSampleBufferGetTotalSampleSize(crossing), 96u);
  CMSampleTimingInfo timing{};
  CHECK_EQ(CMSampleBufferGetSampleTimingInfo(crossing, 2, &timing), noErr);
  CHECK_EQ(CMTimeCompare(timing.presentationTimeStamp, CMTimeMake(2, 1)), 0);
  CFRelease(crossing);
}

void test_mmt_duration_from_declared_next_dts() {
  auto source =
      [[TestByteSource alloc] initWithBytes:mmt_pcm_fixture(MMTFixture::terminal_video_next_dts)
                                       mode:ReadMode::inline_read];
  auto reader = open(source);
  const auto video = last(tracks(reader)[0]);
  CHECK_EQ(CMTimeCompare(video.currentSampleDuration, CMTimeMake(1, 60)), 0);
  const auto info = await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; });
  CHECK(info);
  CHECK_EQ(CMTimeCompare(info.duration, CMTimeMake(145024, 48000)), 0);
}

void test_reader_and_cursors(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::delayed];
  id<MEFormatReader> reader = open(source, nullptr, [IncrementalOptions new]);
  CHECK(reader);
  CHECK_EQ(source.readCount, 0u);

  __block unsigned fileCallbacks = 0;
  __block CMTime duration = kCMTimeInvalid;
  __block NSError *fileError = nil;
  auto fileSignal = dispatch_semaphore_create(0);
  [reader loadFileInfoWithCompletionHandler:^(MEFileInfo *info, NSError *error) {
    ++fileCallbacks;
    fileError = error;
    duration = info ? info.duration : kCMTimeInvalid;
    dispatch_semaphore_signal(fileSignal);
  }];
  NSArray<id<METrackReader>> *loaded = tracks(reader);
  CHECK_EQ(dispatch_semaphore_wait(fileSignal, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)),
           0);
  CHECK(!fileError);
  CHECK_EQ(fileCallbacks, 1u);
  CHECK_EQ(CMTimeCompare(duration, CMTimeMake(37920, 90000)), 0);
  CHECK_EQ(loaded.count, 2u);
  const auto readCount = source.readCount;
  CHECK_GT(readCount, 1u);
  CHECK_GT(source.shortReadCount, 0u);
  CHECK_LE(bytes.length, source.bytesRead);
  CHECK_EQ(tracks(reader).count, 2u);
  CHECK_EQ(source.readCount, readCount);

  id<METrackReader> video = loaded[0], audio = loaded[1];
  METrackInfo *videoInfo = await<METrackInfo *>(
      [&](auto completion) { [video loadTrackInfoWithCompletionHandler:completion]; });
  METrackInfo *audioInfo = await<METrackInfo *>(
      [&](auto completion) { [audio loadTrackInfoWithCompletionHandler:completion]; });
  CHECK(videoInfo.enabled && audioInfo.enabled);
  CHECK_EQ(videoInfo.mediaType, kCMMediaType_Video);
  CHECK_EQ(audioInfo.mediaType, kCMMediaType_Audio);
  CHECK(videoInfo.trackID && audioInfo.trackID && videoInfo.trackID != audioInfo.trackID);
  CHECK_EQ(videoInfo.formatDescriptions.count, 1u);
  CHECK_EQ(audioInfo.formatDescriptions.count, 1u);
  CHECK(videoInfo.requiresFrameReordering && !audioInfo.requiresFrameReordering);
  CHECK_EQ(videoInfo.naturalSize.width, 160);
  CHECK_EQ(videoInfo.naturalSize.height, 96);

  id<MESampleCursor> cursor = first(video), end = last(video), copy = [cursor copyWithZone:nullptr];
  const auto firstDTS = cursor.decodeTimeStamp;
  CHECK(CMFormatDescriptionGetMediaSubType(cursor.currentSampleFormatDescription) ==
        kCMVideoCodecType_MPEG2Video);
  CHECK(cursor.syncInfo.sampleIsFullSync && !cursor.dependencyInfo.sampleDependsOnOthers);
  CHECK_EQ(step(copy, INT64_MAX), 9);
  CHECK_EQ(CMTimeCompare(copy.decodeTimeStamp, end.decodeTimeStamp), 0);
  CHECK_EQ(CMTimeCompare(cursor.decodeTimeStamp, firstDTS), 0);
  CHECK_EQ(step(copy, INT64_MIN), -9);
  CHECK_EQ(step(copy, INT64_MIN), 0);
  CHECK_EQ(step(copy, 1), 1);
  CHECK(copy.dependencyInfo.sampleDependsOnOthers);
  id<MESampleCursor> presented = [cursor copyWithZone:nullptr];
  CHECK_EQ(step(presented, 1, true), 1);
  CHECK(CMTimeCompare(copy.presentationTimeStamp, presented.presentationTimeStamp) > 0);
  CHECK([presented samplesWithEarlierDTSsMayHaveLaterPTSsThanCursor:presented]);
  CHECK([copy samplesWithLaterDTSsMayHaveEarlierPTSsThanCursor:copy]);
  CHECK(![cursor samplesWithEarlierDTSsMayHaveLaterPTSsThanCursor:presented]);
  CHECK(![end samplesWithLaterDTSsMayHaveEarlierPTSsThanCursor:copy]);
  CHECK_EQ(CMTimeCompare(at(video, CMTimeMake(-1, 1)).presentationTimeStamp,
                         cursor.presentationTimeStamp),
           0);
  CHECK_EQ(CMTimeCompare(at(video, presented.presentationTimeStamp).decodeTimeStamp,
                         presented.decodeTimeStamp),
           0);

  id<MESampleCursor> timed = [cursor copyWithZone:nullptr];
  auto time = step_time(timed, CMTimeMake(1, 25));
  CHECK(!time.pinned);
  CHECK_EQ(CMTimeCompare(time.actual, copy.decodeTimeStamp), 0);
  time = step_time(timed, CMTimeMake(-100, 1));
  CHECK(time.pinned);
  CHECK_EQ(CMTimeCompare(time.actual, firstDTS), 0);
  time = step_time(timed, CMTimeMake(1, 25), true);
  CHECK(!time.pinned);
  CHECK_EQ(CMTimeCompare(time.actual, presented.presentationTimeStamp), 0);
  time = step_time(timed, CMTimeMake(100, 1), true);
  CHECK(time.pinned);
  id<MESampleCursor> lastPTS = [timed copyWithZone:nullptr];
  CHECK_EQ(step(lastPTS, INT64_MAX, true), 0);
  CHECK_EQ(CMTimeCompare(time.actual, lastPTS.presentationTimeStamp), 0);
  CHECK_EQ(CMTimeCompare(at(video, kCMTimeNegativeInfinity).presentationTimeStamp,
                         cursor.presentationTimeStamp),
           0);
  CHECK_EQ(
      CMTimeCompare(at(video, kCMTimePositiveInfinity).decodeTimeStamp, lastPTS.decodeTimeStamp),
      0);
  CHECK_EQ(CMTimeCompare(at(audio, kCMTimePositiveInfinity).presentationTimeStamp,
                         last(audio).presentationTimeStamp),
           0);
  time = step_time(timed, timed.currentSampleDuration, true);
  CHECK(!time.pinned);
  time = step_time(timed, CMTimeMake(85899346, INT32_MAX), true);
  CHECK(time.pinned);
  NSError *error = nil;
  step_time(timed, kCMTimeInvalid, true, &error);
  check_error(error, MEErrorInvalidParameter);

  CHECK(![cursor sampleLocationReturningError:&error]);
  check_error(error, MEErrorLocationNotAvailable);
  CHECK(![cursor chunkDetailsReturningError:&error]);
  check_error(error, MEErrorLocationNotAvailable);
  CHECK(!retain_buffer(copy, cursor, &error));
  check_error(error, MEErrorNoSamples);
  CHECK(!retain_buffer(cursor, first(audio), &error));
  check_error(error, MEErrorInvalidParameter);
  auto other = open([[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read]);
  CHECK(!retain_buffer(cursor, first(tracks(other)[0]), &error));
  check_error(error, MEErrorInvalidParameter);

  CHECK_EQ(step(copy, 1), 1);
  auto range = retain_buffer(cursor, copy);
  CHECK_EQ(CMSampleBufferGetNumSamples(range), 3);
  CMSampleTimingInfo timing[3]{};
  CHECK_EQ(CMSampleBufferGetSampleTimingInfoArray(range, 3, timing, nullptr), noErr);
  CHECK_EQ(CMTimeCompare(timing[0].decodeTimeStamp, firstDTS), 0);
  CHECK_EQ(CMTimeCompare(timing[2].presentationTimeStamp, copy.presentationTimeStamp), 0);
  CHECK(CMTimeCompare(timing[1].presentationTimeStamp, timing[2].presentationTimeStamp) > 0);
  CHECK(CMTimeCompare(timing[1].decodeTimeStamp, timing[2].decodeTimeStamp) < 0);
  auto attachments = CMSampleBufferGetSampleAttachmentsArray(range, false);
  CHECK_EQ(CFArrayGetCount(attachments), 3);
  auto bFrame = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 2));
  CHECK_EQ(CFDictionaryGetValue(bFrame, kCMSampleAttachmentKey_NotSync), kCFBooleanTrue);
  CHECK_EQ(CFDictionaryGetValue(bFrame, kCMSampleAttachmentKey_IsDependedOnByOthers),
           kCFBooleanFalse);

  auto videoSingle = retain_buffer(cursor, nil);
  CHECK_EQ(CMSampleBufferGetNumSamples(videoSingle), 1);
  CHECK_EQ(CMSampleBufferGetSampleSize(videoSingle, 0), CMSampleBufferGetSampleSize(range, 0));
  CFRelease(videoSingle);
  auto audioStart = first(audio), audioEnd = last(audio);
  auto audioRange = retain_buffer(audioStart, audioEnd);
  CHECK_GT(CMSampleBufferGetNumSamples(audioRange), 1);
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(CMSampleBufferGetFormatDescription(audioRange)),
           kAudioFormatLinearPCM);
  CHECK_EQ(CMSampleBufferGetSampleSize(audioRange, 0), 2 * sizeof(float));
  CHECK_EQ(CMSampleBufferGetTotalSampleSize(audioRange),
           size_t(CMSampleBufferGetNumSamples(audioRange)) * 2 * sizeof(float));
  CFRelease(audioRange);

  reader = nil;
  loaded = nil;
  video = audio = nil;
  cursor = copy = end = presented = timed = lastPTS = audioStart = audioEnd = nil;
  uint8_t data[4]{};
  CHECK_EQ(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(range), 0, sizeof(data), data),
           noErr);
  CHECK_EQ(data[2], 1);
  CFRelease(range);
}

void test_failures(NSData *bytes) {
  for (auto mode :
       {ReadMode::fail, ReadMode::early_eof, ReadMode::eof_error, ReadMode::oversized}) {
    auto source = [[TestByteSource alloc] initWithBytes:bytes mode:mode];
    auto reader = open(source);
    NSError *error = nil;
    auto info = await<MEFileInfo *>(
        [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &error);
    CHECK(!info);
    check_error(error, MEErrorInternalFailure);
    auto reason = mode == ReadMode::fail        ? @"io-error"
                  : mode == ReadMode::oversized ? @"invalid-read"
                                                : @"early-eof";
    check_reason(error, reason);
    if (mode == ReadMode::fail)
      CHECK_EQ([error.userInfo[NSUnderlyingErrorKey] code], EIO);
    if (mode == ReadMode::eof_error)
      check_error(error.userInfo[NSUnderlyingErrorKey], MEErrorEndOfStream);
    if (mode == ReadMode::early_eof)
      CHECK_GT(source.bytesRead, 0u);
    const auto attempts = source.readCount;
    CHECK(!await<NSArray<id<METrackReader>> *>(
        [&](auto completion) { [reader loadTrackReadersWithCompletionHandler:completion]; },
        &error));
    check_reason(error, reason);
    CHECK_EQ(source.readCount, attempts);
  }

  auto unknown = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  unknown.fileLength = 0;
  NSError *error = nil;
  CHECK(!open(unknown, &error));
  check_error(error, MEErrorUnsupportedFeature);

  auto growing = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto reader = open(growing);
  growing.fileLength += 188;
  CHECK(!await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &error));
  check_error(error, MEErrorParsingFailure);
  check_reason(error, @"source-changed");

  auto shrinking = [[ShrinkingByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  reader = open(shrinking);
  CHECK(reader);
  CHECK(!await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &error));
  check_error(error, MEErrorParsingFailure);
  check_reason(error, @"source-changed");
  CHECK_EQ(shrinking.readCount, 0u);

  auto growing_during_read = [[TestByteSource alloc] initWithBytes:bytes
                                                              mode:ReadMode::grow_after_read];
  reader = open(growing_during_read);
  CHECK(reader);
  CHECK(!await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &error));
  check_error(error, MEErrorParsingFailure);
  check_reason(error, @"source-changed");
  CHECK_GT(growing_during_read.readCount, 0u);

  auto truncated = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  truncated.fileLength += 188;
  reader = open(truncated);
  CHECK(!await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &error));
  check_error(error, MEErrorInternalFailure);
  check_reason(error, @"early-eof");
  CHECK_GT(truncated.readCount, 0u);
}

void test_single_presentable_sync_sample(NSData *bytes) {
  using namespace kirino::media_reader;
  constexpr auto video = TrackKind::video;
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  ReaderSession reference((MEByteSource *)source, bytes.length);
  const auto middle = await<WindowLoad>([&](auto done) {
    reference.perform(^(ReadOperation &operation) {
      auto result = operation.load({.byte_offset = bytes.length / 2});
      done(result, result.error);
    });
  });
  const auto &key = middle.window->recording->track(video).samples().front();
  CHECK(key.random_access && key.source_offset > 0);
  const WindowRequest request{.byte_offset = uint64_t(key.source_offset),
                              .target = WindowTarget{.time = key.presentation,
                                                     .track = video,
                                                     .presentation = false,
                                                     .stop_at_video_target = true},
                              .byte_preroll = 128 * 1024};
  ReaderSession session((MEByteSource *)source, bytes.length);
  const auto short_window = await<WindowLoad>([&](auto done) {
    session.perform(^(ReadOperation &operation) {
      auto result = operation.load(request);
      done(result, result.error);
    });
  });
  const auto &track = short_window.window->recording->track(video);
  CHECK_EQ(track.samples().front().source_offset, key.source_offset);
  const auto next_pts = CMTimeAdd(key.presentation, CMTimeMake(1001, 30000));
  // The next PTS is still at or beyond the last known DTS of this window.
  CHECK(CMTimeCompare(next_pts, track.samples().back().decode) >= 0);
  const auto start = bookmark_cursor(video, {short_window.window, 0});
  const auto next = await<CursorMove>([&](auto done) {
    session.perform(^(ReadOperation &operation) {
      auto result = step_cursor(operation, video, start, int64_t(1), true);
      done(result, result.error);
    });
  });
  CHECK_EQ(next.count, 1);
  CHECK_EQ(CMTimeCompare(next.position.track(video).timestamp(next.position.index, true), next_pts),
           0);
}

void test_avc_presentation_window(NSData *bytes) {
  test_single_presentable_sync_sample(bytes);
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto reader = open(source);
  const auto info = await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; });
  CHECK(info && CMTIME_IS_NUMERIC(info.duration));
  auto video = tracks(reader)[0];
  const auto before_keyframe = CMTimeAdd(CMTimeMake(1024, 48000), CMTimeMake(490 * 1001, 30000));
  auto sought = at(video, CMTimeAdd(before_keyframe, CMTimeMake(1, 50)));
  CHECK_EQ(CMTimeCompare(sought.presentationTimeStamp, before_keyframe), 0);
  auto cursor = at(video, kCMTimeZero);
  for (int64_t frame = 0; frame < 779; ++frame) {
    const auto expected = CMTimeAdd(CMTimeMake(1024, 48000), CMTimeMake(frame * 1001, 30000));
    CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, expected), 0);
    CHECK_EQ(step(cursor, 1, true), frame < 778 ? 1 : 0);
  }
}

void test_hevc_gop_windows(NSData *bytes, int frames, CMTime period) {
  for (bool presentation : {false, true}) {
    auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
    auto video = tracks(open(source))[0];
    auto cursor = presentation ? at(video, kCMTimeZero) : first(video);
    const auto start = presentation ? cursor.presentationTimeStamp : cursor.decodeTimeStamp;
    for (int frame = 1; frame < frames; ++frame) {
      CHECK_EQ(step(cursor, 1, presentation), 1);
      const auto time = presentation ? cursor.presentationTimeStamp : cursor.decodeTimeStamp;
      CHECK_EQ(CMTimeCompare(time, CMTimeAdd(start, CMTimeMultiply(period, frame))), 0);
    }
    CHECK_EQ(step(cursor, 1, presentation), 0);
    CHECK_LE(source.bytesRead, bytes.length * 4);
  }
}

void test_hevc_vbr_seeks(NSData *bytes) {
  for (int64_t frame : {66, 425, 480, 538}) {
    auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
    auto video = tracks(open(source))[0];
    const auto expected = CMTimeAdd(CMTimeMake(1024, 48000), CMTimeMake(frame * 1001, 30000));
    const auto requested = CMTimeAdd(expected, CMTimeMake(1, 1000));
    auto cursor = at(video, requested);
    CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, expected), 0);
    CHECK_EQ(step(cursor, 1, true), 1);
    CHECK_EQ(
        CMTimeCompare(cursor.presentationTimeStamp, CMTimeAdd(expected, CMTimeMake(1001, 30000))),
        0);
  }
}

void test_hevc_tail(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto readers = tracks(open(source));
  auto video = last(readers[0]);
  auto audio = last(readers[1]);
  CHECK_EQ(CMTimeCompare(video.decodeTimeStamp, CMTimeMake(1164081, 90000)), 0);
  CHECK_EQ(CMTimeCompare(audio.decodeTimeStamp, CMTimeMake(611 * 1024 - 1, 48000)), 0);
  CHECK_EQ(step(video, 1), 0);
  CHECK_EQ(step(audio, 1), 0);
  CHECK_LE(source.bytesRead, bytes.length * 4);
}

void test_hevc_vbv_seek(NSData *bytes, int64_t frame) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto video = tracks(open(source))[0];
  const auto expected = CMTimeAdd(CMTimeMake(1024, 48000), CMTimeMake(frame * 1001, 30000));
  auto cursor = at(video, CMTimeAdd(expected, CMTimeMake(1, 1000000)));
  CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, expected), 0);
  CHECK_EQ(step(cursor, 1, true), 1);
  CHECK_EQ(
      CMTimeCompare(cursor.presentationTimeStamp, CMTimeAdd(expected, CMTimeMake(1001, 30000))), 0);
}

void test_hevc_vbv_window_steps(NSData *bytes, int64_t request, int64_t first_pts) {
  using namespace kirino::media_reader;
  for (bool presentation : {false, true}) {
    for (int64_t count : {-1, 1}) {
      auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
      ReaderSession session((MEByteSource *)source, bytes.length);
      const auto window = await<WindowLoad>([&](auto done) {
        session.perform(^(ReadOperation &operation) {
          auto result =
              operation.load({.presentation_time = CMTimeMake(request, 1),
                              .target = WindowTarget{.time = CMTimeMake(request + 1, 1),
                                                     .track = TrackKind::audio,
                                                     .presentation = false,
                                                     .pcm_through = CMTimeMake(request + 1, 1)}});
          done(result, result.error);
        });
      });
      const auto start = bookmark_cursor(TrackKind::video, {window.window, 0});
      CHECK_EQ(CMTimeCompare(start.presentation, CMTimeMake(first_pts, 90000)), 0);
      const auto moved = await<CursorMove>([&](auto done) {
        session.perform(^(ReadOperation &operation) {
          auto result = step_cursor(operation, TrackKind::video, start, count, presentation);
          done(result, result.error);
        });
      });
      CHECK_EQ(moved.count, count);
      const auto origin = presentation ? start.presentation : start.decode;
      const auto wanted = CMTimeAdd(origin, CMTimeMake(count * 1001, 30000));
      const auto actual =
          moved.position.track(TrackKind::video).timestamp(moved.position.index, presentation);
      CHECK_EQ(CMTimeCompare(actual, wanted), 0);
    }
  }
}

void test_hevc_vbv_decode_lookahead(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto video = tracks(open(source))[0];
  auto cursor = at(video, CMTimeMakeWithSeconds(13.73568, 60000));
  while (!cursor.syncInfo.sampleIsFullSync)
    CHECK_EQ(step(cursor, -1), -1);
  const auto before = source.bytesRead;
  // A decoder advances in DTS order while querying the next presented picture.
  // Lookahead at an unsettled window edge must not replay the GOP every few AUs.
  for (int i = 0; i < 500; ++i) {
    id<MESampleCursor> next = [cursor copyWithZone:nil];
    CHECK_EQ(step(next, 1, true), 1);
    CHECK_EQ(step(cursor, 1), 1);
  }
  CHECK_LE(source.bytesRead - before, bytes.length * 4);
}

void test_long_head(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto reader = open(source);
  auto info = await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; });
  CHECK(info);
  CHECK_EQ(CMTimeCompare(info.duration, CMTimeMake(376 * 1024, 48000)), 0);
  CHECK_GT(source.bytesRead, 0u);
  CHECK(source.bytesRead < bytes.length);
  const auto reads = source.readCount;
  // The test source checks the length twice per physical read.
  CHECK_LE(source.lengthQueryCount, 2 * reads + 16);
  auto readers = tracks(reader);
  CHECK_EQ(readers.count, 2u);
  CHECK_EQ(source.readCount, reads);
  reader = nil;

  const auto video = readers[0];
  const auto audio = readers[1];
  @autoreleasepool {
    const auto target = CMTimeMake(4, 1);
    const auto before = source.bytesRead;
    auto middle = at(video, target);
    CHECK_EQ(CMTimeCompare(middle.presentationTimeStamp, CMTimeMake(358320, 90000)), 0);
    CHECK(source.bytesRead > before);
    CHECK(source.bytesRead - before <= 32 * 1024 * 1024);
    auto original = first(video);
    const auto beginning = original.presentationTimeStamp;
    auto copied = (id<MESampleCursor>)[original copyWithZone:nil];
    const auto moved = step_time(copied, CMTimeSubtract(target, beginning), true);
    CHECK(!moved.pinned);
    CHECK_EQ(CMTimeCompare(moved.actual, middle.presentationTimeStamp), 0);
    CHECK_EQ(CMTimeCompare(original.presentationTimeStamp, beginning), 0);
  }
  @autoreleasepool {
    auto begin = first(audio);
    auto end = (id<MESampleCursor>)[begin copyWithZone:nil];
    CHECK_EQ(step(end, 120 * 1024), 120 * 1024);
    CHECK_EQ(CMTimeCompare(end.presentationTimeStamp, CMTimeMake(120 * 1024, 48000)), 0);
    auto range = retain_buffer(begin, end);
    CHECK_EQ(CMSampleBufferGetNumSamples(range), 120 * 1024 + 1);
    CFRelease(range);
    CHECK_EQ(step(end, -120 * 1024, true), -120 * 1024);
    CHECK_EQ(CMTimeCompare(end.presentationTimeStamp, begin.presentationTimeStamp), 0);
  }
  auto tail = last(video);
  CHECK(CMTimeCompare(tail.presentationTimeStamp, CMTimeMake(39, 5)) > 0);
  CHECK_EQ(step(tail, 1), 0);
  auto sequential = first(video);
  const auto decode_start = sequential.decodeTimeStamp;
  for (int i = 1; i < 200; ++i) {
    const auto before = source.bytesRead;
    CHECK_EQ(step(sequential, 1), 1);
    const auto expected = CMTimeAdd(decode_start, CMTimeMake(i, 25));
    if (CMTimeCompare(sequential.decodeTimeStamp, expected) != 0)
      std::fprintf(stderr, "video DTS at sample %d is %.9f, expected %.9f\n", i,
                   CMTimeGetSeconds(sequential.decodeTimeStamp), CMTimeGetSeconds(expected));
    CHECK_EQ(CMTimeCompare(sequential.decodeTimeStamp, expected), 0);
    CHECK(source.bytesRead - before <= 32 * 1024 * 1024);
  }
  CHECK_EQ(step(sequential, 1), 0);
  CHECK_EQ(CMTimeCompare(sequential.decodeTimeStamp, tail.decodeTimeStamp), 0);
  for (int i = 198; i >= 0; --i) {
    CHECK_EQ(step(sequential, -1), -1);
    const auto expected = CMTimeAdd(decode_start, CMTimeMake(i, 25));
    if (CMTimeCompare(sequential.decodeTimeStamp, expected) != 0)
      std::fprintf(stderr, "video DTS at reverse sample %d is %.9f, expected %.9f\n", i,
                   CMTimeGetSeconds(sequential.decodeTimeStamp), CMTimeGetSeconds(expected));
    CHECK_EQ(CMTimeCompare(sequential.decodeTimeStamp, expected), 0);
  }
  CHECK_EQ(step(sequential, -1), 0);
}

void test_sequential_video_reads(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto cursor = at(tracks(open(source))[0], kCMTimeZero);
  const auto beginning = cursor.presentationTimeStamp;
  size_t read_steps = 0;
  for (int64_t frame = 1; frame < 26 * 25; ++frame) {
    const auto before = source.readCount;
    CHECK_EQ(step(cursor, 1, true), 1);
    const auto expected = CMTimeAdd(beginning, CMTimeMake(frame, 25));
    CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, expected), 0);
    read_steps += source.readCount != before;
  }
  CHECK_EQ(step(cursor, 1, true), 0);
  CHECK_LE(read_steps, 8u);
}

void test_retained_cursors(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto readers = tracks(open(source));
  auto video = readers[0];
  auto audio = readers[1];
  auto saved = at(video, CMTimeMake(3, 1));
  auto copy = (id<MESampleCursor>)[saved copyWithZone:nil];
  const auto pts = saved.presentationTimeStamp;
  const auto dts = saved.decodeTimeStamp;
  const auto duration = saved.currentSampleDuration;
  const auto format = saved.currentSampleFormatDescription;
  const auto check_video = [](CMSampleBufferRef buffer) {
    std::vector<uint8_t> data(CMSampleBufferGetTotalSampleSize(buffer));
    CHECK_EQ(CMSampleBufferGetNumSamples(buffer), 1);
    CHECK_EQ(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(buffer), 0, data.size(),
                                        data.data()),
             noErr);
    CFRelease(buffer);
    return data;
  };
  const auto picture = check_video(retain_buffer(saved, nil));

  auto audio_start = at(audio, CMTimeMake(3, 1));
  auto audio_end = (id<MESampleCursor>)[audio_start copyWithZone:nil];
  CHECK_EQ(step(audio_end, 1023), 1023);
  auto active = [NSMutableArray<id<MESampleCursor>> new];
  for (int second = 6; second <= 24; second += 3) {
    auto cursor = at(audio, CMTimeMake(second, 1));
    CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, CMTimeMake(second, 1)), 0);
    [active addObject:cursor];
  }
  auto moved = (id<MESampleCursor>)[audio_start copyWithZone:nil];
  const auto target = active.lastObject.decodeTimeStamp;
  const auto delta = CMTimeSubtract(target, moved.decodeTimeStamp);
  const auto reads = source.readCount;
  const auto result = step_time(moved, delta, false);
  CHECK(!result.pinned);
  CHECK_EQ(CMTimeCompare(result.actual, target), 0);
  CHECK_EQ(source.readCount, reads);

  CHECK_EQ(CMTimeCompare(copy.presentationTimeStamp, pts), 0);
  CHECK_EQ(CMTimeCompare(copy.decodeTimeStamp, dts), 0);
  CHECK_EQ(CMTimeCompare(copy.currentSampleDuration, duration), 0);
  CHECK(CFEqual(copy.currentSampleFormatDescription, format));
  CHECK(check_video(retain_buffer(copy, nil)) == picture);
  CHECK_EQ(step(copy, 1), 1);
  CHECK_EQ(CMTimeCompare(copy.decodeTimeStamp, CMTimeAdd(dts, CMTimeMake(1, 25))), 0);
  CHECK_EQ(CMTimeCompare(saved.decodeTimeStamp, dts), 0);

  auto samples = retain_buffer(audio_start, audio_end);
  CHECK_EQ(CMSampleBufferGetNumSamples(samples), 1024);
  CHECK_EQ(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(samples), CMTimeMake(3, 1)), 0);
  CFRelease(samples);
  CHECK_EQ(active.count, 7u);
}

void test_long_source_change(NSData *bytes) {
  NSMutableData *changed = [bytes mutableCopy];
  auto source = [[TestByteSource alloc] initWithBytes:changed mode:ReadMode::inline_read];
  auto video = tracks(open(source))[0];
  auto cursor = first(video);
  const auto start = cursor.decodeTimeStamp;
  auto *payload = static_cast<uint8_t *>(changed.mutableBytes);
  CHECK_EQ(payload[187], 0xff);
  payload[187] ^= 1;

  NSError *failure = nil;
  step_time(cursor, CMTimeMake(4, 1), true, &failure);
  check_error(failure, MEErrorParsingFailure);
  check_reason(failure, @"source-changed");
  CHECK_EQ(CMTimeCompare(cursor.decodeTimeStamp, start), 0);
  const auto read = source.readCount;
  auto sample = retain_buffer(cursor, nil, &failure);
  CHECK(!sample);
  check_reason(failure, @"source-changed");
  CHECK_EQ(source.readCount, read);
}

void test_long_audio_edit(NSData *bytes) {
  using namespace kirino::media_reader;
  NSMutableData *changed = [bytes mutableCopy];
  auto source = [[TestByteSource alloc] initWithBytes:changed mode:ReadMode::inline_read];
  ReaderSession session((MEByteSource *)source, changed.length);
  NSError *failure = nil;
  const auto rejected = await<BOOL>(
      [&](auto completion) {
        session.perform(^(ReadOperation &operation) {
          const WindowRequest request{.presentation_time = CMTimeMake(3, 1)};
          const auto old = operation.load(request);
          if (!old.window) {
            completion(NO, old.error);
            return;
          }
          auto *input = static_cast<uint8_t *>(changed.mutableBytes);
          for (const auto &sample : old.window->recording->track(TrackKind::audio).samples()) {
            if (sample.source_offset < 4096)
              continue;
            const auto start = uint64_t(sample.source_offset);
            const auto end = std::min<uint64_t>(changed.length, start + 188);
            for (auto at = start; at + 8 < end; ++at) {
              if (input[at] != 0xff || (input[at + 1] & 0xf6) != 0xf0)
                continue;
              input[at + 8] ^= 1;
              const auto replay = operation.load(request);
              completion(!replay.window, replay.error);
              return;
            }
          }
          completion(NO, nil);
        });
      },
      &failure);
  CHECK(rejected);
  check_error(failure, MEErrorParsingFailure);
  check_reason(failure, @"source-changed");
}

void test_window_limit_retry(NSData *bytes) {
  const auto create = [&] {
    auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
    return open(source);
  };
  const auto load = [](id<MEFormatReader> reader, NSError **error = nullptr) {
    return await<MEFileInfo *>(
        [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, error);
  };
  auto active = [NSMutableArray<id<MEFormatReader>> new];
  for (size_t i = 0; i < 16; ++i) {
    @autoreleasepool {
      auto reader = create();
      CHECK(load(reader));
      [active addObject:reader];
    }
  }
  auto retry = create();
  NSError *failure = nil;
  CHECK(!load(retry, &failure));
  check_reason(failure, @"window-limit");
  [active removeAllObjects];
  CHECK(load(retry));
}

void test_long_cursor_cancellation(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  id<MESampleCursor> cursor;
  @autoreleasepool {
    cursor = first(tracks(open(source))[0]);
  }
  [source holdFutureReads];
  auto signal = dispatch_semaphore_create(0);
  auto calls = std::make_shared<std::atomic_size_t>(0);
  __block NSError *failure = nil;
  [cursor stepByPresentationTime:CMTimeMake(4, 1)
               completionHandler:^(CMTime, BOOL, NSError *error) {
                 ++*calls;
                 failure = error;
                 dispatch_semaphore_signal(signal);
               }];
  auto pending = [source takeHeldRequest];
  CHECK(cursor);
  cursor = nil;
  CHECK_EQ(dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)), 0);
  check_reason(failure, @"cancelled");
  pending([NSData data], nil);
  pending([NSData data], nil);
  CHECK_EQ(calls->load(), 1u);
}

void test_ts_partial_audio_head(NSData *bytes) {
  const auto offsets = fixture_pes_offsets(bytes, 0x101);
  CHECK(!offsets.empty());
  const auto *packet = static_cast<const uint8_t *>(bytes.bytes) + offsets.front();
  const size_t payload = packet[3] & 0x20 ? 5 + packet[4] : 4;
  CHECK_LE(payload + 9, 188u);
  const size_t header = 9 + packet[payload + 8];
  CHECK_LE(payload + header + 7, 188u);
  CHECK_EQ(packet[payload + header], 0xff);

  // Prepend a partial ADTS frame inside the first audio PES. Its fragment
  // takes the PES timestamp and shifts the parser's interpolated timestamps
  // for the following complete frames until the next PES.
  std::array<uint8_t, 188> prefix;
  prefix.fill(0xff);
  std::copy_n(packet, 3, prefix.begin());
  prefix[3] = 0x30 | ((packet[3] - 1) & 15);
  const size_t start = prefix.size() - header - 5;
  prefix[4] = uint8_t(start - 5);
  prefix[5] = 0;
  std::copy_n(packet + payload, header, prefix.begin() + start);
  const size_t length = (size_t(packet[payload + 4]) << 8 | packet[payload + 5]) + 5;
  CHECK_LE(length, 65535u);
  prefix[start + 4] = uint8_t(length >> 8);
  prefix[start + 5] = uint8_t(length);
  std::fill(prefix.end() - 5, prefix.end(), 0x42);
  NSMutableData *changed = [bytes mutableCopy];
  auto *continuation = static_cast<uint8_t *>(changed.mutableBytes) + offsets.front();
  continuation[1] &= ~0x40;
  continuation[3] |= 0x20;
  continuation[4] = uint8_t(payload + header - 5);
  continuation[5] = 0;
  std::fill(continuation + 6, continuation + payload + header, 0xff);
  [changed replaceBytesInRange:NSMakeRange(offsets.front(), 0)
                     withBytes:prefix.data()
                        length:prefix.size()];

  auto source = [[TestByteSource alloc] initWithBytes:changed mode:ReadMode::inline_read];
  auto readers = tracks(open(source));
  auto audio = readers[1];
  auto head = first(audio);
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(head.currentSampleFormatDescription),
           kAudioFormatLinearPCM);
  CHECK(CMTimeGetSeconds(last(audio).presentationTimeStamp) > 7.9);
  auto middle = at(audio, CMTimeMake(4, 1));
  CHECK(std::abs(CMTimeGetSeconds(middle.presentationTimeStamp) - 4) < 1.0 / 48000);
  auto pcm = retain_buffer(middle, nil);
  CHECK_EQ(CMSampleBufferGetNumSamples(pcm), 1);
  CFRelease(pcm);
}

void test_ts_packet_fragments(NSData *bytes) {
  for (const auto range : {NSMakeRange(0, bytes.length - 71), NSMakeRange(68, bytes.length - 68)}) {
    auto truncated = [bytes subdataWithRange:range];
    auto source = [[TestByteSource alloc] initWithBytes:truncated mode:ReadMode::inline_read];
    auto readers = tracks(open(source));
    for (id<METrackReader> reader in readers) {
      auto middle = at(reader, CMTimeMake(4, 1));
      CHECK(std::abs(CMTimeGetSeconds(middle.presentationTimeStamp) - 4) < 0.1);
      auto buffer = retain_buffer(middle, nil);
      CHECK(buffer);
      CFRelease(buffer);
      auto tail = last(reader);
      CHECK(CMTimeGetSeconds(tail.presentationTimeStamp) >= 7.5);
      CHECK_EQ(step(tail, 1), 0);
    }
  }
}

void test_pcm_preroll(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto audio = first(tracks(open(source))[1]);
  constexpr int64_t frames = 3 * 48000;
  auto end = (id<MESampleCursor>)[audio copyWithZone:nil];
  auto before = source.bytesRead;
  CHECK_EQ(step(end, frames - 1), frames - 1);
  CHECK_LE(source.bytesRead - before, 32u * 1024 * 1024);
  CHECK_EQ(CMTimeCompare(end.decodeTimeStamp, CMTimeMake(frames - 1, 48000)), 0);
  before = source.bytesRead;
  auto buffer = retain_buffer(audio, end);
  CHECK_LE(source.bytesRead - before, 32u * 1024 * 1024);
  CHECK_EQ(CMSampleBufferGetNumSamples(buffer), frames);
  CHECK_EQ(CMSampleBufferGetTotalSampleSize(buffer), frames * 6 * sizeof(float));
  CFRelease(buffer);
  CHECK_EQ(step(end, 1), 1);
  CHECK_EQ(CMTimeCompare(end.decodeTimeStamp, CMTimeMake(3, 1)), 0);
}

void test_adts_surround(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto reader = open(source);
  auto audio = first(tracks(reader)[1]);
  const auto format = audio.currentSampleFormatDescription;
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(format), kAudioFormatLinearPCM);
  const auto *asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format);
  CHECK(asbd && asbd->mChannelsPerFrame == 6);
  size_t layout_size = 0;
  const auto *layout = CMAudioFormatDescriptionGetChannelLayout(format, &layout_size);
  CHECK(layout && layout_size && layout->mNumberChannelDescriptions == 6);
  const auto start = audio.decodeTimeStamp;
  auto end = (id<MESampleCursor>)[audio copyWithZone:nil];
  CHECK_EQ(step(end, 1024), 1024);
  CHECK_EQ(CMTimeCompare(end.decodeTimeStamp, CMTimeAdd(start, CMTimeMake(1024, 48000))), 0);
  auto sample = retain_buffer(audio, end);
  CHECK_EQ(CMSampleBufferGetNumSamples(sample), 1025);
  CHECK_EQ(CMSampleBufferGetTotalSampleSize(sample), 1025 * 6 * sizeof(float));
  CFRelease(sample);
}

void check_adts_pcm(const kirino::media_reader::Track &reference, id<MESampleCursor> begin) {
  using namespace kirino::media_reader;
  const auto format = begin.currentSampleFormatDescription;
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(format), kAudioFormatLinearPCM);
  const auto *asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format);
  CHECK(asbd && asbd->mSampleRate == 48000 && asbd->mChannelsPerFrame == 2);
  const auto time = begin.presentationTimeStamp;
  constexpr size_t count = 8192;
  auto end = (id<MESampleCursor>)[begin copyWithZone:nil];
  CHECK_EQ(step(end, count - 1), count - 1);
  const auto blocks = reference.samples();
  const auto after = std::ranges::upper_bound(
      blocks, time, [](CMTime a, CMTime b) { return CMTimeCompare(a, b) < 0; },
      &Sample::presentation);
  CHECK(after != blocks.begin());
  const auto &block = *std::prev(after);
  const auto offset = CMTimeConvertScale(CMTimeSubtract(time, block.presentation), 48000,
                                         kCMTimeRoundingMethod_Default);
  CHECK(CMTIME_IS_NUMERIC(offset) && !CMTIME_HAS_BEEN_ROUNDED(offset));
  CHECK(offset.value >= 0 && size_t(offset.value) < block.sample_count());
  const auto index = block.first_index() + size_t(offset.value);
  CHECK_EQ(CMTimeCompare(end.presentationTimeStamp, reference.timestamp(index + count - 1, true)),
           0);
  const auto expected_buffer = reference.copy_sample_buffer(index, index + count - 1);
  const auto positioned_buffer = retain_buffer(begin, end);
  CHECK(expected_buffer && positioned_buffer);
  CHECK_EQ(CMSampleBufferGetNumSamples(expected_buffer), count);
  CHECK_EQ(CMSampleBufferGetNumSamples(positioned_buffer), count);

  std::vector<float> expected(2 * count), positioned(2 * count);
  CHECK_EQ(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(expected_buffer), 0,
                                      expected.size() * sizeof(float), expected.data()),
           noErr);
  CHECK_EQ(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(positioned_buffer), 0,
                                      positioned.size() * sizeof(float), positioned.data()),
           noErr);
  CFRelease(expected_buffer);
  CFRelease(positioned_buffer);
  float peak = 0, difference = 0;
  for (size_t i = 0; i < expected.size(); ++i) {
    CHECK(std::isfinite(expected[i]) && std::isfinite(positioned[i]));
    peak = std::max(peak, std::abs(expected[i]));
    difference = std::max(difference, std::abs(positioned[i] - expected[i]));
  }
  CHECK_GT(peak, 0.01f);
  CHECK_GT(0.001f, difference);
}

void test_adts_sbr(NSData *bytes) {
  using namespace kirino::media_reader;
  auto continuous_source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  ReaderSession session((MEByteSource *)continuous_source, int64_t(bytes.length));
  auto done = dispatch_semaphore_create(0);
  __block WindowLoad continuous;
  session.perform(^(ReadOperation &operation) {
    continuous = operation.load({.read_through_end = true});
    dispatch_semaphore_signal(done);
  });
  CHECK_EQ(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)), 0);
  CHECK(continuous.window && continuous.window->ends_recording && !continuous.error);
  const auto &reference = continuous.window->recording->track(TrackKind::audio);
  for (const auto target :
       {CMTimeMake(4, 1), CMTimeMake(5, 1), CMTimeMake(6, 1), CMTimeMake(19, 2)}) {
    auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
    auto audio = tracks(open(source))[1];
    const auto before = source.bytesRead;
    auto begin = at(audio, target);
    CHECK_GT(source.bytesRead, before);
    CHECK_LE(source.bytesRead - before, max_recording_read_bytes);
    const auto time = begin.presentationTimeStamp;
    CHECK(CMTimeCompare(time, target) <= 0);
    CHECK(CMTimeCompare(target, CMTimeAdd(time, CMTimeMake(1, 48000))) < 0);
    check_adts_pcm(reference, begin);
  }

  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::inline_read];
  auto audio = tracks(open(source))[1];
  auto cursor = first(audio);
  constexpr int64_t frames = 4 * 48000;
  CHECK_EQ(step(cursor, frames), frames);
  CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, reference.timestamp(frames, true)), 0);
  check_adts_pcm(reference, cursor);
  CHECK_EQ(step(cursor, -frames), -frames);
  CHECK_EQ(CMTimeCompare(cursor.presentationTimeStamp, reference.timestamp(0, true)), 0);
  auto tail = last(audio);
  CHECK_EQ(CMTimeCompare(tail.presentationTimeStamp,
                         reference.timestamp(reference.sample_count() - 1, true)),
           0);
}

void test_timeout(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::held];
  auto reader = open(source);
  NSError *failure = nil;
  CHECK(!await<MEFileInfo *>(
      [&](auto completion) { [reader loadFileInfoWithCompletionHandler:completion]; }, &failure));
  check_error(failure, MEErrorInternalFailure);
  check_reason(failure, @"timeout");

  auto pending = [source takeHeldRequest];
  pending([NSData data], nil);
  CHECK(!await<NSArray<id<METrackReader>> *>(
      [&](auto completion) { [reader loadTrackReadersWithCompletionHandler:completion]; },
      &failure));
  check_reason(failure, @"timeout");
  CHECK_EQ(source.readCount, 1u);
}

void test_cancellation(NSData *bytes) {
  auto source = [[TestByteSource alloc] initWithBytes:bytes mode:ReadMode::held];
  id<MEFormatReader> reader;
  @autoreleasepool {
    reader = open(source);
  }
  __weak id<MEFormatReader> observed = reader;
  auto signal = dispatch_semaphore_create(0);
  __block NSError *failure = nil;
  auto calls = std::make_shared<std::atomic_uint>(0);
  [reader loadFileInfoWithCompletionHandler:^(MEFileInfo *, NSError *error) {
    if (++*calls == 1)
      failure = error;
    dispatch_semaphore_signal(signal);
  }];
  auto pending = [source takeHeldRequest];
  reader = nil;
  CHECK(!observed);
  CHECK_EQ(dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)), 0);
  check_error(failure, MEErrorInternalFailure);
  check_reason(failure, @"cancelled");
  __weak TestByteSource *observedSource = source;
  source = nil;
  pending([NSData data], nil);
  pending(nil, [NSError errorWithDomain:NSPOSIXErrorDomain code:EIO userInfo:nil]);
  CHECK_EQ(calls->load(), 1u);
  for (unsigned retry = 0; observedSource && retry < 20; ++retry)
    [NSThread sleepForTimeInterval:0.01];
  CHECK(!observedSource);
}
} // namespace

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    try {
      CHECK(argc == 2 || argc == 3);
      if (std::string_view(argv[1]) == "mmt-selection") {
        test_mmt_service_selection();
        return 0;
      }
      if (std::string_view(argv[1]) == "mmt-pcm") {
        test_mmt_pcm();
        test_mmt_duration_from_declared_next_dts();
        test_mmt_selected_audio_track();
        test_mmt_fractional_audio_timestamps();
        test_mmt_audio_timestamp_overlap();
        test_mmt_positioned_mix();
        return 0;
      }
      NSData *bytes = [NSData dataWithContentsOfFile:@(argv[1])];
      CHECK(bytes.length > 4096);
      if (argc == 3) {
        const std::string_view codec(argv[2]);
        if (codec == "format-selection") {
          test_format_selection(bytes);
          return 0;
        }
        if (codec == "hevc-vbv-long") {
          test_hevc_vbv_seek(bytes, 364);
          test_hevc_vbv_seek(bytes, 411);
          test_hevc_vbv_window_steps(bytes, 11, 1353270);
          test_hevc_vbv_decode_lookahead(bytes);
          return 0;
        }
        if (codec == "hevc-vbv-window") {
          test_hevc_vbv_seek(bytes, 275);
          test_hevc_vbv_seek(bytes, 411);
          test_hevc_vbv_seek(bytes, 587);
          test_hevc_vbv_window_steps(bytes, 8, 962880);
          test_hevc_vbv_window_steps(bytes, 15, 1443360);
          return 0;
        }
        if (codec == "hevc-burst") {
          test_hevc_gop_windows(bytes, 270, CMTimeMake(1001, 30000));
          return 0;
        }
        if (codec == "hevc-tail") {
          test_hevc_tail(bytes);
          return 0;
        }
        if (codec == "hevc-vbr-window") {
          test_hevc_gop_windows(bytes, 779, CMTimeMake(1001, 30000));
          test_hevc_vbr_seeks(bytes);
          return 0;
        }
        if (codec == "hevc-window") {
          test_hevc_gop_windows(bytes, 600, CMTimeMake(1, 30));
          return 0;
        }
        if (codec == "avc-window") {
          test_avc_presentation_window(bytes);
          return 0;
        }
        if (codec == "head") {
          test_long_head(bytes);
          test_long_source_change(bytes);
          test_long_audio_edit(bytes);
          test_long_cursor_cancellation(bytes);
          test_ts_partial_audio_head(bytes);
          test_ts_packet_fragments(bytes);
          return 0;
        }
        if (codec == "retained-cursors") {
          test_sequential_video_reads(bytes);
          test_retained_cursors(bytes);
          return 0;
        }
        if (codec == "pcm-preroll") {
          test_pcm_preroll(bytes);
          return 0;
        }
        if (codec == "adts-surround") {
          test_adts_surround(bytes);
          return 0;
        }
        if (codec == "adts-sbr") {
          test_adts_sbr(bytes);
          return 0;
        }
        if (codec == "avc-loss" || codec == "hevc-loss") {
          test_video_loss(bytes);
          return 0;
        }
        if (codec == "avc-reset") {
          test_reject_clock_reset(bytes);
          return 0;
        }
        const bool mpeg2_change = codec == "mpeg2-change" || codec == "mpeg2-pid-change";
        if (mpeg2_change || codec == "avc-change" || codec == "hevc-change") {
          test_video_format_switch(bytes, true, mpeg2_change, codec == "mpeg2-pid-change");
          return 0;
        }
        CHECK(codec == "avc" || codec == "avc-active-sets" || codec == "hevc" ||
              codec == "hevc-latm" || codec == "hevc-start" || codec == "hevc-pps" ||
              codec == "services");
        if (codec == "avc-active-sets")
          test_avc_active_parameter_sets(bytes);
        else if (codec == "services")
          test_ts_service_selection(bytes);
        else if (codec == "hevc-pps")
          test_video_format_switch(bytes, false);
        else if (codec == "hevc-start")
          test_hevc_cra_start(bytes);
        else {
          test_nal_video(bytes, codec != "avc");
          if (codec == "hevc") {
            test_hevc_bla_suppresses_rasl(bytes);
            test_hevc_pps_temporal_id(bytes);
          }
        }
        return 0;
      }
      test_window_limit_retry(bytes);
      test_reader_and_cursors(bytes);
      test_failures(bytes);
      test_timeout(bytes);
      test_cancellation(bytes);
      return 0;
    } catch (const std::exception &error) {
      std::fprintf(stderr, "%s\n", error.what());
      return 1;
    }
  }
}
