// SPDX-License-Identifier: MPL-2.0
#include "video_surface_evidence.hpp"
#import <AVFoundation/AVFoundation.h>

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 5) {
      fprintf(stderr, "usage: video_probe input.mov width height frame_count\n");
      return 64;
    }
    const int width = atoi(argv[2]), height = atoi(argv[3]), count = atoi(argv[4]);
    if (width <= 0 || height <= 0 || count <= 0 || count > 3)
      return 64;
    report(@{
      @"stage" : @"capability",
      @"hevc_hardware_decode" : @(VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)),
      @"os" : NSProcessInfo.processInfo.operatingSystemVersionString
    });
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[1]]];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    NSError *error = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    if (!track || !reader) {
      report(@{@"stage" : @"reader", @"error" : error.description ?: @"no video track"});
      return 1;
    }
    AVAssetReaderTrackOutput *output =
        [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    output.alwaysCopiesSampleData = NO;
    [reader addOutput:output];
    if (![reader startReading]) {
      report(@{@"stage" : @"reader", @"error" : reader.error.description});
      return 1;
    }
    DecodeEvidence state(width, height);
    VTDecompressionOutputCallbackRecord callback{decoded, &state};
    VTDecompressionSessionRef session = nullptr;
    size_t sent = 0;
    OSStatus submission = noErr;
    while (CMSampleBufferRef sample = [output copyNextSampleBuffer]) {
      if (!CMSampleBufferGetFormatDescription(sample)) {
        CFDictionaryRef attachments = CMCopyDictionaryOfAttachments(
            kCFAllocatorDefault, sample, kCMAttachmentMode_ShouldPropagate);
        report(@{
          @"stage" : @"reader_marker",
          @"sample_count" : @(CMSampleBufferGetNumSamples(sample)),
          @"attachments" : ([(__bridge NSDictionary *)attachments description] ?: @"none")
        });
        if (attachments)
          CFRelease(attachments);
        CFRelease(sample);
        continue;
      }
      if (!session) {
        auto format = CMSampleBufferGetFormatDescription(sample);
        auto dimensions = CMVideoFormatDescriptionGetDimensions(format);
        auto codec = CMFormatDescriptionGetMediaSubType(format);
        report(@{
          @"stage" : @"compressed",
          @"width" : @(dimensions.width),
          @"height" : @(dimensions.height),
          @"hevc" : @(codec == kCMVideoCodecType_HEVC),
          @"extensions" :
              ([(__bridge NSDictionary *)CMFormatDescriptionGetExtensions(format) description]
                   ?: @"none")
        });
        auto extensions = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(format);
        NSData *hvcc =
            extensions[(__bridge id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms]
                      [@"hvcC"];
        bool main10 = hvcc.length > 1 && (static_cast<const uint8_t *>(hvcc.bytes)[1] & 31) == 2;
        bool progressive =
            [extensions[(__bridge id)kCMFormatDescriptionExtension_FieldCount] isEqual:@1];
        bool inputTenBit = [extensions[@"BitsPerComponent"] isEqual:@10];
        report(@{
          @"stage" : @"input_contract",
          @"main10" : @(main10),
          @"progressive" : @(progressive),
          @"bits10" : @(inputTenBit)
        });
        if (codec != kCMVideoCodecType_HEVC || dimensions.width != width ||
            dimensions.height != height || !main10 || !progressive || !inputTenBit) {
          CFRelease(sample);
          return 1;
        }
        NSDictionary *spec = @{
          (__bridge id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES
        };
        NSDictionary *attrs = @{
          (__bridge id)
          kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
          (__bridge id)kCVPixelBufferIOSurfacePropertiesKey : @{},
          (__bridge id)kCVPixelBufferMetalCompatibilityKey : @YES
        };
        auto status = VTDecompressionSessionCreate(
            kCFAllocatorDefault, format, (__bridge CFDictionaryRef)spec,
            (__bridge CFDictionaryRef)attrs, &callback, &session);
        report(@{@"stage" : @"decoder_create", @"status" : @(status), @"require_hardware" : @YES});
        if (status) {
          CFRelease(sample);
          return 1;
        }
      }
      VTDecodeInfoFlags flags = 0;
      submission = VTDecompressionSessionDecodeFrame(session, sample, 0, nullptr, &flags);
      report(@{
        @"stage" : @"submit",
        @"status" : @(submission),
        @"flags" : @(flags),
        @"bytes" : @(CMSampleBufferGetTotalSampleSize(sample))
      });
      CFRelease(sample);
      if (submission)
        break;
      ++sent;
      if (sent > 3)
        break;
    }
    auto finish = session ? VTDecompressionSessionFinishDelayedFrames(session) : -1;
    auto wait = session ? VTDecompressionSessionWaitForAsynchronousFrames(session) : -1;
    CFTypeRef hardware = nullptr;
    auto hwStatus =
        session ? VTSessionCopyProperty(
                      session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                      kCFAllocatorDefault, &hardware)
                : -1;
    bool usingHardware = hardware && CFEqual(hardware, kCFBooleanTrue);
    if (hardware)
      CFRelease(hardware);
    AVSampleBufferDisplayLayer *layer = [AVSampleBufferDisplayLayer new];
    AVSampleBufferRenderSynchronizer *sync = [AVSampleBufferRenderSynchronizer new];
    [sync addRenderer:layer];
    size_t enqueued = 0;
    for (auto sample : state.presentation) {
      if (layer.sampleBufferRenderer.readyForMoreMediaData) {
        [layer.sampleBufferRenderer enqueueSampleBuffer:sample];
        ++enqueued;
      }
    }
    [sync setRate:1 time:kCMTimeZero];
    auto clockBefore = CMTimeGetSeconds(sync.currentTime);
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
    auto clockAfter = CMTimeGetSeconds(sync.currentTime);
    [sync setRate:0];
    report(@{
      @"stage" : @"enqueue_clock",
      @"enqueued" : @(enqueued),
      @"renderer_status" : @(layer.sampleBufferRenderer.status),
      @"renderer_error" : layer.sampleBufferRenderer.error.description ?: @"",
      @"clock_before" : @(clockBefore),
      @"clock_after" : @(clockAfter),
      @"clock_advanced" : @(clockAfter > clockBefore),
      @"visible_output_observed" : @NO
    });
    bool passed = sent == count && state.received == count && state.valid == count &&
                  state.gpu == count && usingHardware && !submission && !finish && !wait &&
                  reader.status == AVAssetReaderStatusCompleted;
    report(@{
      @"stage" : @"summary",
      @"pass_decode_surface_metal" : @(passed),
      @"sent" : @(sent),
      @"received" : @(state.received),
      @"valid_surfaces" : @(state.valid),
      @"gpu_readbacks" : @(state.gpu),
      @"using_hardware" : @(usingHardware),
      @"hardware_property_status" : @(hwStatus),
      @"finish_status" : @(finish),
      @"wait_status" : @(wait),
      @"reader_status" : @(reader.status),
      @"reader_error" : reader.error.description ?: @""
    });
    [layer.sampleBufferRenderer flush];
    if (session) {
      VTDecompressionSessionInvalidate(session);
      CFRelease(session);
    }
    return passed ? 0 : 1;
  }
}
