// SPDX-License-Identifier: MPL-2.0
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <vector>

static void report(NSDictionary *value) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:value
                                                 options:NSJSONWritingSortedKeys
                                                   error:nil];
  puts([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding].UTF8String);
  fflush(stdout);
}

struct DecodeEvidence {
  size_t width;
  size_t height;
  size_t received = 0;
  size_t valid = 0;
  size_t gpu = 0;
  std::vector<CMSampleBufferRef> presentation;
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  CVMetalTextureCacheRef cache = nullptr;

  DecodeEvidence(size_t w, size_t h) : width(w), height(h) {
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
  bool transfer = attachment(image, kCVImageBufferTransferFunctionKey,
                             kCVImageBufferTransferFunction_ITU_R_2100_HLG);
  bool matrix =
      attachment(image, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020);
  bool chroma =
      attachment(image, kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_Left);
  auto surface = CVPixelBufferGetIOSurface(image);
  bool metadata = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange &&
                  width == state.width && height == state.height && planes == 2 && primaries &&
                  transfer && matrix && chroma && surface;
  bool textureValid = false;
  bool readbackValid = false;
  uint64_t checksum = 0;
  CVMetalTextureRef textures[2] = {};
  if (metadata && state.cache) {
    const MTLPixelFormat formats[] = {MTLPixelFormatR16Unorm, MTLPixelFormatRG16Unorm};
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
      id<MTLBuffer> readback = [state.device newBufferWithLength:4096
                                                         options:MTLResourceStorageModeShared];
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
              for (size_t col = 0; col < (plane ? 32 : 16); ++col)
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
                         isEqual:(__bridge id)kCVImageBufferTransferFunction_ITU_R_2100_HLG] &&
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
    @"hlg_transfer" : @(transfer),
    @"bt2020_matrix" : @(matrix),
    @"left_chroma_attachment" : @(chroma),
    @"metal_import" : @(textureValid),
    @"metal_readback" : @(readbackValid),
    @"readback_checksum" : @(checksum),
    @"sample_create_status" : @(sampleStatus),
    @"sample_hlg_bt2020" : @(sampleMetadata),
    @"pts_seconds" : @(CMTimeGetSeconds(pts))
  });
}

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
