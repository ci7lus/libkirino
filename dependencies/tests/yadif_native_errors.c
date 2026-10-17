// SPDX-License-Identifier: MPL-2.0
/* Native FFmpeg graph test for the S1 test-only Metal failure injection. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <CoreVideo/CoreVideo.h>

#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/yadif.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_videotoolbox.h>
#include <libavutil/opt.h>

#define WIDTH 64
#define HEIGHT 64

typedef struct TestGraph {
  AVFilterGraph *graph;
  AVFilterContext *source;
  AVFilterContext *filter;
  AVFilterContext *sink;
  AVBufferRef *device;
  AVBufferRef *frames;
} TestGraph;

static void fail(const char *message, int code) {
  char detail[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, detail, sizeof(detail));
  fprintf(stderr, "FAIL: %s: %s (%d)\n", message, detail, code);
  exit(1);
}

static void require_av(const char *message, int code) {
  if (code < 0)
    fail(message, code);
}

static void init_graph(TestGraph *test, int failure_stage, const char *mode, const char *deint) {
  char filter_options[192];
  snprintf(filter_options, sizeof(filter_options),
           "mode=%s:parity=auto:deint=%s:kirino_test_failure_stage=%d", mode, deint, failure_stage);

  require_av("create VideoToolbox device",
             av_hwdevice_ctx_create(&test->device, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, NULL, NULL, 0));
  test->frames = av_hwframe_ctx_alloc(test->device);
  if (!test->frames)
    fail("allocate VideoToolbox frames context", AVERROR(ENOMEM));
  AVHWFramesContext *frames = (AVHWFramesContext *)test->frames->data;
  frames->format = AV_PIX_FMT_VIDEOTOOLBOX;
  frames->sw_format = AV_PIX_FMT_NV12;
  frames->width = WIDTH;
  frames->height = HEIGHT;
  frames->initial_pool_size = 12;
  ((AVVTFramesContext *)frames->hwctx)->color_range = AVCOL_RANGE_MPEG;
  require_av("initialize VideoToolbox frame pool", av_hwframe_ctx_init(test->frames));

  test->graph = avfilter_graph_alloc();
  if (!test->graph)
    fail("allocate filter graph", AVERROR(ENOMEM));

  char source_options[192];
  snprintf(source_options, sizeof(source_options),
           "video_size=%dx%d:pix_fmt=%d:time_base=1/25:pixel_aspect=1/"
           "1:frame_rate=25/1",
           WIDTH, HEIGHT, AV_PIX_FMT_NV12);
  require_av("create buffer source",
             avfilter_graph_create_filter(&test->source, avfilter_get_by_name("buffer"), "source",
                                          source_options, NULL, test->graph));

  AVBufferSrcParameters *parameters = av_buffersrc_parameters_alloc();
  if (!parameters)
    fail("allocate buffer source parameters", AVERROR(ENOMEM));
  parameters->format = AV_PIX_FMT_VIDEOTOOLBOX;
  parameters->time_base = (AVRational){1, 25};
  parameters->width = WIDTH;
  parameters->height = HEIGHT;
  parameters->sample_aspect_ratio = (AVRational){1, 1};
  parameters->frame_rate = (AVRational){25, 1};
  parameters->hw_frames_ctx = test->frames;
  int result = av_buffersrc_parameters_set(test->source, parameters);
  av_free(parameters);
  require_av("set buffer source parameters", result);

  require_av("create injected YADIF filter",
             avfilter_graph_create_filter(&test->filter, avfilter_get_by_name("yadif_videotoolbox"),
                                          "yadif", filter_options, NULL, test->graph));
  require_av("create buffer sink",
             avfilter_graph_create_filter(&test->sink, avfilter_get_by_name("buffersink"), "sink",
                                          NULL, NULL, test->graph));
  require_av("link source to YADIF", avfilter_link(test->source, 0, test->filter, 0));
  require_av("link YADIF to sink", avfilter_link(test->filter, 0, test->sink, 0));
  require_av("configure graph", avfilter_graph_config(test->graph, NULL));
}

static void set_interlaced_metadata(CVPixelBufferRef pixel_buffer) {
  int field_count = 2;
  CFNumberRef count = CFNumberCreate(NULL, kCFNumberIntType, &field_count);
  if (!count)
    fail("create field-count attachment", AVERROR(ENOMEM));
  CVBufferSetAttachment(pixel_buffer, kCVImageBufferFieldCountKey, count,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel_buffer, kCVImageBufferFieldDetailKey,
                        kCVImageBufferFieldDetailTemporalTopFirst,
                        kCVAttachmentMode_ShouldPropagate);
  CFRelease(count);
}

static AVFrame *make_input(TestGraph *test, int index) {
  AVFrame *frame = av_frame_alloc();
  if (!frame)
    fail("allocate input frame", AVERROR(ENOMEM));
  require_av("allocate VideoToolbox input surface", av_hwframe_get_buffer(test->frames, frame, 0));
  frame->pts = index;
  frame->duration = 1;
  frame->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
  frame->color_range = AVCOL_RANGE_MPEG;
  set_interlaced_metadata((CVPixelBufferRef)frame->data[3]);
  return frame;
}

static int submit(TestGraph *test, int index) {
  AVFrame *frame = make_input(test, index);
  int result = av_buffersrc_add_frame_flags(test->source, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
  av_frame_free(&frame);
  return result;
}

static void verify_progressive_metadata(const AVFrame *frame) {
  if (frame->flags & (AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST))
    fail("YADIF output retained interlaced AVFrame flags", AVERROR_INVALIDDATA);
  if (frame->format != AV_PIX_FMT_VIDEOTOOLBOX || !frame->data[3])
    fail("YADIF output is not a VideoToolbox surface", AVERROR_INVALIDDATA);
}

static void free_graph(TestGraph *test) {
  avfilter_graph_free(&test->graph);
  av_buffer_unref(&test->frames);
  av_buffer_unref(&test->device);
}

static int expected_failure(int stage) {
  switch (stage) {
  case 1:
  case 2:
  case 5:
  case 6:
    return AVERROR(ENOMEM);
  case 3:
  case 4:
    return AVERROR_EXTERNAL;
  default:
    return AVERROR_INVALIDDATA;
  }
}

static void test_injected_failure(int stage) {
  TestGraph test = {0};
  init_graph(&test, stage, "send_field", "all");
  for (int index = 0; index < 3; ++index)
    require_av("submit injected-error input", submit(&test, index));
  AVFrame *output = av_frame_alloc();
  if (!output)
    fail("allocate error-test output frame", AVERROR(ENOMEM));
  int result = av_buffersink_get_frame(test.sink, output);
  av_frame_free(&output);
  if (result != expected_failure(stage))
    fail("injected Metal failure did not reach the graph caller",
         result < 0 ? result : AVERROR_INVALIDDATA);
  fprintf(stderr, "PASS: injected Metal failure stage %d returned %d\n", stage, result);
  free_graph(&test);
}

static AVFrame *read_output(TestGraph *test) {
  AVFrame *output = av_frame_alloc();
  if (!output)
    fail("allocate output frame", AVERROR(ENOMEM));
  int result = av_buffersink_get_frame(test->sink, output);
  if (result < 0) {
    av_frame_free(&output);
    fail("read YADIF output", result);
  }
  return output;
}

static void test_second_field_failure(int trigger) {
  TestGraph test = {0};
  init_graph(&test, 7, "send_field", "all");
  for (int index = 0; index < 3; ++index)
    require_av("submit second-field input", submit(&test, index));

  AVFrame *output = read_output(&test);
  verify_progressive_metadata(output);
  av_frame_free(&output);

  YADIFContext *yadif = test.filter->priv;
  if (!yadif->frame_pending)
    fail("first field did not leave a pending second field", AVERROR_INVALIDDATA);

  int result;
  if (trigger == 0) {
    output = av_frame_alloc();
    if (!output)
      fail("allocate second-field output frame", AVERROR(ENOMEM));
    result = av_buffersink_get_frame(test.sink, output);
    av_frame_free(&output);
  } else if (trigger == 1) {
    /* Deliver a new frame directly to YADIF's real FFmpeg input callback. */
    result = ff_yadif_filter_frame(test.filter->inputs[0], make_input(&test, 3));
  } else {
    require_av("submit source EOF", av_buffersrc_add_frame_flags(test.source, NULL, 0));
    /* The pending-field branch runs before the source's EOF is requested. */
    result = ff_yadif_request_frame(test.filter->outputs[0]);
  }
  if (result != AVERROR(ENOMEM))
    fail("second-field-only injection did not reach the graph caller",
         result < 0 ? result : AVERROR_INVALIDDATA);
  if (yadif->frame_pending)
    fail("second-field error left a pending field behind", AVERROR_INVALIDDATA);

  const char *path = trigger == 0   ? "sink request"
                     : trigger == 1 ? "direct FFmpeg new-input callback"
                                    : "request-frame with EOF queued (pending-field branch)";
  fprintf(stderr, "PASS: first field succeeded, second field failed during %s\n", path);
  free_graph(&test);
}

static void drain_queued_outputs(TestGraph *test) {
  for (;;) {
    AVFrame *output = av_frame_alloc();
    if (!output)
      fail("allocate queued output frame", AVERROR(ENOMEM));
    int result = av_buffersink_get_frame_flags(test->sink, output, AV_BUFFERSINK_FLAG_NO_REQUEST);
    av_frame_free(&output);
    if (result == AVERROR(EAGAIN))
      return;
    require_av("drain queued YADIF output", result);
  }
}

static void test_eof_tail_error_propagation(void) {
  TestGraph test = {0};
  init_graph(&test, 0, "send_frame", "all");

  for (int index = 0; index < 3; ++index) {
    int result = ff_yadif_filter_frame(test.filter->inputs[0], make_input(&test, index));
    require_av("deliver EOF-tail setup frame", result);
    drain_queued_outputs(&test);
  }

  YADIFContext *yadif = test.filter->priv;
  if (!yadif->cur || !yadif->next || yadif->frame_pending)
    fail("EOF-tail setup did not leave a non-pending YADIF state", AVERROR_INVALIDDATA);
  require_av("queue source EOF", av_buffersrc_add_frame_flags(test.source, NULL, 0));
  require_av("arm EOF-tail Metal command-buffer failure",
             av_opt_set_int(test.filter->priv, "kirino_test_failure_stage", 1, 0));

  int result = ff_yadif_request_frame(test.filter->outputs[0]);
  if (result != AVERROR(ENOMEM))
    fail("EOF-tail error was not propagated from ff_yadif_filter_frame",
         result < 0 ? result : AVERROR_INVALIDDATA);
  if (yadif->current_field != YADIF_FIELD_BACK_END || yadif->eof)
    fail("EOF-tail failure did not stop before marking EOF complete", AVERROR_INVALIDDATA);
  fprintf(stderr, "PASS: EOF-tail ff_yadif_filter_frame error propagated to "
                  "request caller\n");
  free_graph(&test);
}

static void test_progressive_clone_metadata_cleanup(void) {
  TestGraph test = {0};
  init_graph(&test, 0, "send_frame", "interlaced");
  CVPixelBufferRef first_input_surface = NULL;
  for (int index = 0; index < 2; ++index) {
    AVFrame *frame = make_input(&test, index);
    frame->flags &= ~AV_FRAME_FLAG_INTERLACED;
    if (index == 0) {
      first_input_surface = (CVPixelBufferRef)frame->data[3];
      CVPixelBufferRetain(first_input_surface);
    }
    require_av("submit progressive metadata input",
               av_buffersrc_add_frame_flags(test.source, frame, AV_BUFFERSRC_FLAG_KEEP_REF));
    av_frame_free(&frame);
  }

  AVFrame *output = read_output(&test);
  verify_progressive_metadata(output);
  if ((CVPixelBufferRef)output->data[3] != first_input_surface)
    fail("progressive output did not retain the cloned input surface", AVERROR_INVALIDDATA);
  CFTypeRef field_count =
      CVBufferCopyAttachment(first_input_surface, kCVImageBufferFieldCountKey, NULL);
  if (!field_count)
    fail("dependency mutated progressive input attachment", AVERROR_INVALIDDATA);
  CFRelease(field_count);
  av_frame_free(&output);
  CVPixelBufferRelease(first_input_surface);
  fprintf(stderr, "PASS: progressive clone clears AVFrame flags and preserves "
                  "input attachments\n");
  free_graph(&test);
}

int kirino_yadif_native_errors_main(void) {
  av_log_set_level(AV_LOG_ERROR);
  for (int stage = 1; stage <= 6; ++stage)
    test_injected_failure(stage);
  for (int trigger = 0; trigger < 3; ++trigger)
    test_second_field_failure(trigger);
  test_eof_tail_error_propagation();
  test_progressive_clone_metadata_cleanup();
  puts("native FFmpeg YADIF graph injection: 11 cases passed");
  return 0;
}
