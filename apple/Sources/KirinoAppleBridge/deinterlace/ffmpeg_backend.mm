// SPDX-License-Identifier: MPL-2.0
#include "backend_internal.hpp"
#import <Foundation/Foundation.h>
extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_videotoolbox.h>
#include <libavutil/pixdesc.h>
}
#include <climits>
#include <cstdio>
#include <stdexcept>
#include <string>
@interface KDNativeFrameLease : NSObject {
@public
  AVFrame *frame;
}
@end
@implementation KDNativeFrameLease

- (void)dealloc {
  av_frame_free(&frame);
}

@end

namespace kd {
namespace {
void require(int result) {
  if (result < 0)
    throw std::runtime_error("FFmpeg backend error " + std::to_string(result));
}

CFDictionaryRef signature(CVPixelBufferRef buffer) {
  auto values = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                          &kCFTypeDictionaryValueCallBacks);
  if (!values)
    throw std::bad_alloc();
  for (auto key : {kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey,
                   kCVImageBufferTransferFunctionKey, kCVImageBufferPixelAspectRatioKey,
                   kCVImageBufferCleanApertureKey, kCVImageBufferChromaLocationTopFieldKey,
                   kCVImageBufferChromaLocationBottomFieldKey}) {
    auto value = CVBufferCopyAttachment(buffer, key, nullptr);
    if (value) {
      CFDictionarySetValue(values, key, value);
      CFRelease(value);
    }
  }
  return values;
}

KDStatus owned_buffer(AVFrame *frame, CVPixelBufferRef *output) {
  auto native = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
  auto surface = CVPixelBufferGetIOSurface(native);
  CVPixelBufferRef wrapper = nullptr;
  auto attributes = @{
    (__bridge NSString *)
    kCVPixelBufferPixelFormatTypeKey : @(CVPixelBufferGetPixelFormatType(native)),
    (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES
  };
  if (!surface ||
      CVPixelBufferCreateWithIOSurface(nullptr, surface, (__bridge CFDictionaryRef)attributes,
                                       &wrapper) != kCVReturnSuccess) {
    av_frame_free(&frame);
    return KD_FAILED;
  }
  if (wrapper == native) {
    CVPixelBufferRelease(wrapper);
    av_frame_free(&frame);
    return KD_FAILED;
  }
  // The distinct wrapper keeps an AVBufferPool lease alive without a retain
  // cycle.
  auto lease = [[KDNativeFrameLease alloc] init];
  lease->frame = frame;
  CVBufferSetAttachment(wrapper, CFSTR("org.libkirino.deinterlace.native-frame"),
                        (__bridge CFTypeRef)lease, kCVAttachmentMode_ShouldNotPropagate);
  CVBufferPropagateAttachments(native, wrapper);
  *output = wrapper;
  return KD_OK;
}

bool attachment(CVPixelBufferRef buffer, CFStringRef key, CFStringRef value) {
  auto actual = CVBufferCopyAttachment(buffer, key, nullptr);
  bool equal = actual && CFEqual(actual, value);
  if (actual)
    CFRelease(actual);
  return equal;
}

void descriptors(AVFrame *frame, CVPixelBufferRef buffer) {
  auto pixel_format = CVPixelBufferGetPixelFormatType(buffer);
  frame->color_range = pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                           ? AVCOL_RANGE_JPEG
                           : AVCOL_RANGE_MPEG;
  if (attachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2))
    frame->colorspace = AVCOL_SPC_BT709;
  else if (attachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4))
    frame->colorspace = AVCOL_SPC_SMPTE170M;
  if (attachment(buffer, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2))
    frame->color_primaries = AVCOL_PRI_BT709;
  if (attachment(buffer, kCVImageBufferTransferFunctionKey,
                 kCVImageBufferTransferFunction_ITU_R_709_2))
    frame->color_trc = AVCOL_TRC_BT709;
  if (attachment(buffer, kCVImageBufferChromaLocationTopFieldKey,
                 kCVImageBufferChromaLocation_Left))
    frame->chroma_location = AVCHROMA_LOC_LEFT;
  else if (attachment(buffer, kCVImageBufferChromaLocationTopFieldKey,
                      kCVImageBufferChromaLocation_Center))
    frame->chroma_location = AVCHROMA_LOC_CENTER;
  auto value = CVBufferCopyAttachment(buffer, kCVImageBufferPixelAspectRatioKey, nullptr);
  if (value && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
    auto dictionary = static_cast<CFDictionaryRef>(value);
    auto horizontal = static_cast<CFNumberRef>(
        CFDictionaryGetValue(dictionary, kCVImageBufferPixelAspectRatioHorizontalSpacingKey));
    auto vertical = static_cast<CFNumberRef>(
        CFDictionaryGetValue(dictionary, kCVImageBufferPixelAspectRatioVerticalSpacingKey));
    int32_t num = 0, den = 0;
    if (horizontal && vertical && CFGetTypeID(horizontal) == CFNumberGetTypeID() &&
        CFGetTypeID(vertical) == CFNumberGetTypeID() &&
        CFNumberGetValue(horizontal, kCFNumberSInt32Type, &num) &&
        CFNumberGetValue(vertical, kCFNumberSInt32Type, &den) && num > 0 && den > 0)
      frame->sample_aspect_ratio = {num, den};
  }
  if (value)
    CFRelease(value);
}

struct Cadence {
  const char *mode;
  unsigned interlaced_outputs;
};

Cadence yadif_cadence(KDOutputRate rate) {
  switch (rate) {
  case KD_OUTPUT_PER_FIELD:
    return {"send_field", 2};
  case KD_OUTPUT_PER_FRAME:
    return {"send_frame", 1};
  }
  throw std::logic_error("unaccepted KD output rate");
}

class FFmpegBackend final : public Backend {
  const Cadence cadence;
  AVBufferRef *device = nullptr;
  AVBufferRef *frames = nullptr;
  AVFilterGraph *graph = nullptr;
  AVFilterContext *source = nullptr;
  AVFilterContext *sink = nullptr;
  int width = 0, height = 0;
  OSType pixel_format = 0;
  int64_t sequence = 0;
  bool draining = false;
  CFDictionaryRef format_signature = nullptr;

  void configure(const KDFrame &input) {
    width = static_cast<int>(CVPixelBufferGetWidth(input.buffer));
    height = static_cast<int>(CVPixelBufferGetHeight(input.buffer));
    pixel_format = CVPixelBufferGetPixelFormatType(input.buffer);
    require(av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0));
    frames = av_hwframe_ctx_alloc(device);
    if (!frames)
      throw std::bad_alloc();
    auto *context = reinterpret_cast<AVHWFramesContext *>(frames->data);
    context->format = AV_PIX_FMT_VIDEOTOOLBOX;
    context->sw_format = AV_PIX_FMT_NV12;
    context->width = width;
    context->height = height;
    auto *vt = static_cast<AVVTFramesContext *>(context->hwctx);
    vt->color_range = pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                          ? AVCOL_RANGE_JPEG
                          : AVCOL_RANGE_MPEG;
    require(av_hwframe_ctx_init(frames));
    graph = avfilter_graph_alloc();
    if (!graph)
      throw std::bad_alloc();
    source = avfilter_graph_alloc_filter(graph, avfilter_get_by_name("buffer"), "input");
    if (!source)
      throw std::bad_alloc();
    auto *parameters = av_buffersrc_parameters_alloc();
    if (!parameters)
      throw std::bad_alloc();
    parameters->format = AV_PIX_FMT_VIDEOTOOLBOX;
    parameters->width = width;
    parameters->height = height;
    parameters->time_base = {1, 1};
    parameters->frame_rate = {1, 2};
    parameters->sample_aspect_ratio = {0, 1};
    parameters->hw_frames_ctx = frames;
    parameters->color_range = vt->color_range;
    if (attachment(input.buffer, kCVImageBufferYCbCrMatrixKey,
                   kCVImageBufferYCbCrMatrix_ITU_R_709_2))
      parameters->color_space = AVCOL_SPC_BT709;
    else if (attachment(input.buffer, kCVImageBufferYCbCrMatrixKey,
                        kCVImageBufferYCbCrMatrix_ITU_R_601_4))
      parameters->color_space = AVCOL_SPC_SMPTE170M;
    auto status = av_buffersrc_parameters_set(source, parameters);
    av_free(parameters);
    require(status);
    require(avfilter_init_str(source, nullptr));
    AVFilterContext *filter = nullptr;
    auto arguments = std::string("mode=") + cadence.mode + ":parity=auto:deint=interlaced";
    require(avfilter_graph_create_filter(&filter, avfilter_get_by_name("yadif_videotoolbox"),
                                         "yadif", arguments.c_str(), nullptr, graph));
    require(avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "output",
                                         nullptr, nullptr, graph));
    require(avfilter_link(source, 0, filter, 0));
    require(avfilter_link(filter, 0, sink, 0));
    require(avfilter_graph_config(graph, nullptr));
    format_signature = signature(input.buffer);
  }

public:
  explicit FFmpegBackend(KDOutputRate rate) : cadence(yadif_cadence(rate)) {}

  // deint=interlaced passes a progressive picture through once in either mode.
  unsigned outputs(KDFieldOrder order) const noexcept override {
    return order == KD_PROGRESSIVE ? 1 : cadence.interlaced_outputs;
  }

  ~FFmpegBackend() override {
    avfilter_graph_free(&graph);
    av_buffer_unref(&frames);
    av_buffer_unref(&device);
    if (format_signature)
      CFRelease(format_signature);
  }

  KDStatus send(const KDFrame &input) override {
    if (draining)
      return KD_INVALID;
    if (!CVPixelBufferGetIOSurface(input.buffer))
      return KD_UNSUPPORTED;
    if (!graph)
      configure(input);
    if (CVPixelBufferGetWidth(input.buffer) != static_cast<size_t>(width) ||
        CVPixelBufferGetHeight(input.buffer) != static_cast<size_t>(height) ||
        CVPixelBufferGetPixelFormatType(input.buffer) != pixel_format)
      return KD_UNSUPPORTED;
    auto current_signature = signature(input.buffer);
    bool compatible = CFEqual(format_signature, current_signature);
    CFRelease(current_signature);
    if (!compatible)
      return KD_UNSUPPORTED;
    if (sequence >= INT64_MAX / 2)
      return KD_LIMIT;
    auto *frame = av_frame_alloc();
    if (!frame)
      throw std::bad_alloc();
    frame->format = AV_PIX_FMT_VIDEOTOOLBOX;
    frame->width = width;
    frame->height = height;
    frame->hw_frames_ctx = av_buffer_ref(frames);
    auto retained = CVPixelBufferRetain(input.buffer);
    frame->buf[0] = av_buffer_create(
        reinterpret_cast<uint8_t *>(retained), sizeof(CVPixelBufferRef),
        [](void *, uint8_t *data) {
          CVPixelBufferRelease(reinterpret_cast<CVPixelBufferRef>(data));
        },
        nullptr, 0);
    if (!frame->buf[0])
      CVPixelBufferRelease(retained);
    if (!frame->buf[0] || !frame->hw_frames_ctx) {
      av_frame_free(&frame);
      throw std::bad_alloc();
    }
    frame->data[3] = reinterpret_cast<uint8_t *>(retained);
    // Filter timestamps are ordinal tokens; processor owns exact rational media
    // intervals.
    frame->pts = sequence * 2;
    frame->duration = 2;
    frame->time_base = {1, 1};
    if (input.order != KD_PROGRESSIVE)
      frame->flags |= AV_FRAME_FLAG_INTERLACED;
    if (input.order == KD_TOP_FIRST)
      frame->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
    descriptors(frame, input.buffer);
    auto result = av_buffersrc_add_frame_flags(source, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
    av_frame_free(&frame);
    if (result == AVERROR(EAGAIN))
      return KD_AGAIN;
    require(result);
    ++sequence;
    return KD_OK;
  }

  KDStatus receive(CVPixelBufferRef *output) override {
    if (!graph)
      return draining ? KD_END : KD_AGAIN;
    auto *frame = av_frame_alloc();
    if (!frame)
      throw std::bad_alloc();
    auto result = av_buffersink_get_frame(sink, frame);
    if (result == AVERROR(EAGAIN)) {
      av_frame_free(&frame);
      return KD_AGAIN;
    }
    if (result == AVERROR_EOF) {
      av_frame_free(&frame);
      return KD_END;
    }
    if (result < 0) {
      av_frame_free(&frame);
      require(result);
    }
    if (frame->format != AV_PIX_FMT_VIDEOTOOLBOX || !frame->data[3]) {
      av_frame_free(&frame);
      return KD_FAILED;
    }
    return owned_buffer(frame, output);
  }

  KDStatus drain() override {
    if (draining)
      return KD_OK;
    if (graph)
      require(av_buffersrc_add_frame_flags(source, nullptr, 0));
    draining = true;
    return KD_OK;
  }
};
} // namespace

std::unique_ptr<Backend> make_backend(const KDMethod &method) {
  switch (method.algorithm) {
  case KD_ALGORITHM_YADIF:
    return std::make_unique<FFmpegBackend>(method.rate);
  }
  throw std::logic_error("unaccepted KD algorithm");
}
} // namespace kd
