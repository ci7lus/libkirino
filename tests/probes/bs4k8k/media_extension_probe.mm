// SPDX-License-Identifier: MPL-2.0
#import <AVFoundation/AVFoundation.h>
#import <MediaExtension/MediaExtension.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>

static CMTime frameTime(int64_t index) { return CMTimeMake(index * 1024, 48000); }

@interface KirinoProbeCursor : NSObject <MESampleCursor>
@property(nonatomic) int64_t position;
@end

@implementation KirinoProbeCursor

- (CMTime)presentationTimeStamp {
  return frameTime(self.position);
}

- (CMTime)decodeTimeStamp {
  return self.presentationTimeStamp;
}

- (CMTime)currentSampleDuration {
  return frameTime(1);
}

- (CMFormatDescriptionRef)currentSampleFormatDescription {
  static CMAudioFormatDescriptionRef format;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    AudioStreamBasicDescription asbd = {};
    asbd.mSampleRate = 48000;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket = asbd.mBytesPerFrame = 8;
    asbd.mFramesPerPacket = 1;
    asbd.mChannelsPerFrame = 2;
    asbd.mBitsPerChannel = 32;
    AudioChannelLayout layout = {};
    layout.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
    OSStatus status = CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, sizeof(layout),
                                                     &layout, 0, nullptr, nullptr, &format);
    assert(status == noErr && format);
  });
  return format;
}

- (id)copyWithZone:(NSZone *)zone {
  KirinoProbeCursor *copy = [[KirinoProbeCursor allocWithZone:zone] init];
  copy.position = self.position;
  return copy;
}

- (void)stepInDecodeOrderByCount:(int64_t)count
               completionHandler:(void (^)(int64_t, NSError *))completion {
  int64_t original = self.position;
  self.position = count > 2    ? 2
                  : count < -2 ? 0
                               : std::clamp(original + count, int64_t(0), int64_t(2));
  completion(self.position - original, nil);
}

- (void)stepInPresentationOrderByCount:(int64_t)count
                     completionHandler:(void (^)(int64_t, NSError *))completion {
  [self stepInDecodeOrderByCount:count completionHandler:completion];
}

- (void)stepByDecodeTime:(CMTime)delta
       completionHandler:(void (^)(CMTime, BOOL, NSError *))completion {
  double target = CMTimeGetSeconds(CMTimeAdd(self.decodeTimeStamp, delta));
  if (!std::isfinite(target)) {
    completion(kCMTimeInvalid, NO,
               [NSError errorWithDomain:MediaExtensionErrorDomain
                                   code:MEErrorInvalidParameter
                               userInfo:nil]);
    return;
  }
  double frame = target * 48000 / 1024;
  BOOL pinned = frame < 0 || frame >= 3;
  self.position = frame < 0 ? 0 : frame >= 3 ? 2 : int64_t(std::floor(frame));
  completion(self.decodeTimeStamp, pinned, nil);
}

- (void)stepByPresentationTime:(CMTime)delta
             completionHandler:(void (^)(CMTime, BOOL, NSError *))completion {
  [self stepByDecodeTime:delta completionHandler:completion];
}

- (MESampleLocation *)sampleLocationReturningError:(NSError **)error {
  if (error)
    *error = [NSError errorWithDomain:MediaExtensionErrorDomain
                                 code:MEErrorLocationNotAvailable
                             userInfo:nil];
  return nil;
}

- (void)loadSampleBufferContainingSamplesToEndCursor:(id<MESampleCursor>)end
                                   completionHandler:
                                       (void (^)(CMSampleBufferRef, NSError *))completion {
  (void)end;
  CMBlockBufferRef block = nullptr;
  CMSampleBufferRef sample = nullptr;
  OSStatus status = CMBlockBufferCreateWithMemoryBlock(
      kCFAllocatorDefault, nullptr, 1024 * 8, kCFAllocatorDefault, nullptr, 0, 1024 * 8, 0, &block);
  if (status == noErr) {
    status = CMBlockBufferFillDataBytes(0, block, 0, 1024 * 8);
  }
  CMSampleTimingInfo timing = {CMTimeMake(1, 48000), self.presentationTimeStamp,
                               self.decodeTimeStamp};
  size_t size = 8;
  if (status == noErr)
    status =
        CMSampleBufferCreateReady(kCFAllocatorDefault, block, self.currentSampleFormatDescription,
                                  1024, 1, &timing, 1, &size, &sample);
  NSError *error = status == noErr
                       ? nil
                       : [NSError errorWithDomain:NSOSStatusErrorDomain code:status userInfo:nil];
  completion(sample, error);
  if (sample)
    CFRelease(sample);
  if (block)
    CFRelease(block);
}

@end

@interface KirinoProbeTrack : NSObject <METrackReader>
@end
@implementation KirinoProbeTrack

- (void)loadTrackInfoWithCompletionHandler:(void (^)(METrackInfo *, NSError *))completion {
  KirinoProbeCursor *cursor = [KirinoProbeCursor new];
  METrackInfo *info = [[METrackInfo alloc]
       initWithMediaType:kCMMediaType_Audio
                 trackID:1
      formatDescriptions:@[ (__bridge id)cursor.currentSampleFormatDescription ]];
  info.naturalTimescale = 48000;
  completion(info, nil);
}

- (void)generateSampleCursorAtPresentationTimeStamp:(CMTime)time
                                  completionHandler:
                                      (void (^)(id<MESampleCursor>, NSError *))completion {
  KirinoProbeCursor *cursor = [KirinoProbeCursor new];
  [cursor stepByPresentationTime:time
               completionHandler:^(CMTime actual, BOOL pinned, NSError *error) {
                 (void)actual;
                 (void)pinned;
                 completion(error ? nil : cursor, error);
               }];
}

- (void)generateSampleCursorAtFirstSampleInDecodeOrderWithCompletionHandler:
    (void (^)(id<MESampleCursor>, NSError *))completion {
  completion([KirinoProbeCursor new], nil);
}

- (void)generateSampleCursorAtLastSampleInDecodeOrderWithCompletionHandler:
    (void (^)(id<MESampleCursor>, NSError *))completion {
  KirinoProbeCursor *cursor = [KirinoProbeCursor new];
  cursor.position = 2;
  completion(cursor, nil);
}

@end

@interface KirinoProbeReader : NSObject <MEFormatReader>
@property(nonatomic, strong) MEByteSource *source;
@end
@implementation KirinoProbeReader

- (void)loadFileInfoWithCompletionHandler:(void (^)(MEFileInfo *, NSError *))completion {
  MEFileInfo *info = [MEFileInfo new];
  info.duration = frameTime(3);
  completion(info, nil);
}

- (void)loadMetadataWithCompletionHandler:(void (^)(NSArray<AVMetadataItem *> *,
                                                    NSError *))completion {
  completion(@[], nil);
}

- (void)loadTrackReadersWithCompletionHandler:(void (^)(NSArray<id<METrackReader>> *,
                                                        NSError *))completion {
  completion(@[ [KirinoProbeTrack new] ], nil);
}

@end

@interface KirinoProbeExtension : NSObject <MEFormatReaderExtension>
@end
@implementation KirinoProbeExtension

- (id<MEFormatReader>)formatReaderWithByteSource:(MEByteSource *)source
                                         options:(MEFormatReaderInstantiationOptions *)options
                                           error:(NSError **)error {
  (void)options;
  (void)error;
  KirinoProbeReader *reader = [KirinoProbeReader new];
  reader.source = source;
  return reader;
}

@end

#ifdef KIRINO_PROBE_MAIN
int main() {
  @autoreleasepool {
    KirinoProbeReader *reader = [KirinoProbeReader new];
    __block unsigned checks = 0;
    [reader loadFileInfoWithCompletionHandler:^(MEFileInfo *info, NSError *error) {
      assert(!error && CMTimeCompare(info.duration, frameTime(3)) == 0);
      ++checks;
    }];
    [reader loadTrackReadersWithCompletionHandler:^(NSArray<id<METrackReader>> *tracks,
                                                    NSError *error) {
      assert(!error && tracks.count == 1);
      ++checks;
      [tracks[0] loadTrackInfoWithCompletionHandler:^(METrackInfo *info, NSError *e) {
        assert(!e && info.mediaType == kCMMediaType_Audio && info.trackID == 1);
        ++checks;
      }];
    }];
    KirinoProbeCursor *a = [KirinoProbeCursor new];
    KirinoProbeCursor *b = [a copy];
    [b stepInDecodeOrderByCount:INT64_MAX
              completionHandler:^(int64_t steps, NSError *e) {
                assert(!e && steps == 2 && a.position == 0 && b.position == 2);
                ++checks;
              }];
    [b stepInPresentationOrderByCount:-1
                    completionHandler:^(int64_t steps, NSError *e) {
                      assert(!e && steps == -1 && b.position == 1);
                      ++checks;
                    }];
    NSError *locationError = nil;
    assert(![b sampleLocationReturningError:&locationError]);
    assert(locationError.code == MEErrorLocationNotAvailable);
    ++checks;
    [b loadSampleBufferContainingSamplesToEndCursor:nil
                                  completionHandler:^(CMSampleBufferRef sample, NSError *e) {
                                    assert(!e && sample &&
                                           CMSampleBufferGetNumSamples(sample) == 1024);
                                    assert(CMTimeCompare(
                                               CMSampleBufferGetPresentationTimeStamp(sample),
                                               frameTime(1)) == 0);
                                    assert(CMBlockBufferGetDataLength(
                                               CMSampleBufferGetDataBuffer(sample)) == 8192);
                                    ++checks;
                                  }];
    [b stepByPresentationTime:CMTimeMake(10, 1)
            completionHandler:^(CMTime actual, BOOL pinned, NSError *e) {
              assert(!e && pinned && CMTimeCompare(actual, frameTime(2)) == 0);
              ++checks;
            }];
    assert(checks == 8);
    std::printf("{\"checks\":%u,\"protocol_runtime\":true,\"pcm_sample\":true,"
                "\"mmt_read\":false,\"os_extension_load\":false,\"quick_look\":false}\n",
                checks);
  }
}
#endif
