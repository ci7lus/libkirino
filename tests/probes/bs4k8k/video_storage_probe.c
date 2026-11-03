/* SPDX-License-Identifier: MPL-2.0 */
#include "libavcodec/avcodec.h"
#include "libavcodec/h2645_parse.h"
#include "libavcodec/hevc/parse.h"
#include "libavformat/avformat.h"
#include "libavutil/mem.h"
#include "libavutil/refstruct.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#endif

#define CHECK(value)                                                                               \
  do {                                                                                             \
    if (!(value)) {                                                                                \
      fprintf(stderr, "CHECK %s:%d: %s\n", __FILE__, __LINE__, #value);                            \
      abort();                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct Budget {
  size_t used, peak, limit, denied_size, reserves, failures;
  unsigned max_width, reject_profile, validated;
  void *retired_payload;
  unsigned payload_destructs, postfree_checks;
} Budget;

typedef struct Lease {
  Budget *budget;
  size_t bytes;
} Lease;

static void release_lease(void *opaque, uint8_t *data) {
  Lease *lease = (Lease *)data;
  Budget *b = lease->budget;
  size_t bytes = lease->bytes;
  if (b->retired_payload) {
    CHECK(b->payload_destructs == 1);
#if __has_feature(address_sanitizer)
    CHECK(__asan_address_is_poisoned(b->retired_payload));
#endif
    b->postfree_checks++;
    b->retired_payload = NULL;
  }
  av_free(lease);
  CHECK(bytes <= b->used);
  b->used -= bytes;
}

static int reserve(void *opaque, const AVVideoStorageRequest *request, AVBufferRef **out) {
  Budget *b = opaque;
  *out = NULL;
  if (request->width) {
    b->validated++;
    if ((b->max_width && request->width > b->max_width) ||
        (b->reject_profile && request->profile == b->reject_profile))
      return AVERROR(ENOTSUP);
  }
  if (request->bytes > b->limit - b->used || (b->denied_size && request->bytes == b->denied_size)) {
    b->failures++;
    return AVERROR(ENOBUFS);
  }
  Lease *lease = av_mallocz(sizeof(*lease));
  CHECK(lease);
  lease->budget = b;
  lease->bytes = request->bytes;
  *out = av_buffer_create((uint8_t *)lease, sizeof(*lease), release_lease, NULL, 0);
  CHECK(*out);
  b->used += request->bytes;
  if (b->used > b->peak)
    b->peak = b->used;
  b->reserves++;
  return 0;
}

static void payload_destruct(AVRefStructOpaque opaque, void *object) {
  Budget *b = opaque.nc;
  CHECK(!b->payload_destructs);
  CHECK(b->used > 0);
  b->retired_payload = object;
  b->payload_destructs++;
}

static void refstruct_control(void) {
  Budget b = {.limit = 4096};
  AVBufferRef *lease = NULL;
  AVVideoStorageRequest request = {.kind = AV_VIDEO_STORAGE_WORKSPACE,
                                   .bytes = av_refstruct_storage_size(256)};
  CHECK(reserve(&b, &request, &lease) == 0);
  void *payload = av_refstruct_alloc_ext_storage(256, 0, &b, payload_destruct, &lease);
  CHECK(payload && !lease);
  ((uint8_t *)payload)[0] = 0x5a;
  void *alias = av_refstruct_ref(payload);
  av_refstruct_unref(&payload);
  CHECK(!b.payload_destructs && b.used == request.bytes);
  CHECK(((uint8_t *)alias)[0] == 0x5a);
  av_refstruct_unref(&alias);
  CHECK(b.payload_destructs == 1 && b.postfree_checks == 1 && !b.used);
  CHECK(reserve(&b, &request, &lease) == 0);
  CHECK(!av_refstruct_alloc_ext_storage(SIZE_MAX, 0, NULL, NULL, &lease));
  CHECK(lease && b.used == request.bytes);
  av_buffer_unref(&lease);
  CHECK(!b.used);
  payload = av_refstruct_alloc_ext_storage(256, 0, NULL, NULL, &lease);
  CHECK(payload && !lease);
  av_refstruct_unref(&payload);
  AVRefStructPool *pool = av_refstruct_pool_alloc(256, 0);
  CHECK(pool);
  payload = av_refstruct_pool_get(pool);
  memset(payload, 0x55, 256);
  av_refstruct_unref(&payload);
  payload = av_refstruct_pool_get(pool);
  CHECK(payload);
  av_refstruct_pool_uninit(&pool);
  av_refstruct_unref(&payload);
  CHECK(!b.used);
  printf("refstruct shared-ref/after-free/failure/null/pool controls passed\n");
}

static uint8_t *escaped_nal(int escapes, int *size) {
  int nal = 2 + escapes * 4 + 1;
  uint8_t *input = av_mallocz(nal + 4 + AV_INPUT_BUFFER_PADDING_SIZE);
  CHECK(input);
  input[0] = nal >> 24;
  input[1] = nal >> 16;
  input[2] = nal >> 8;
  input[3] = nal;
  input[4] = 0x4e;
  input[5] = 1;
  for (int i = 0; i < escapes; i++)
    input[6 + 4 * i + 2] = 3;
  input[nal + 3] = 0x80;
  *size = nal + 4;
  return input;
}

static void rbsp_control(void) {
  Budget b = {.limit = 1024 * 1024};
  AVVideoStorageHooks hooks = {.opaque = &b, .reserve = reserve};
  H2645Packet packet = {.storage_hooks = &hooks};
  int size, flags = H2645_FLAG_IS_NALFF | H2645_FLAG_SMALL_PADDING | H2645_FLAG_USE_REF;
  uint8_t *input = escaped_nal(4096, &size);
  CHECK(ff_h2645_packet_split(&packet, input, size, NULL, 4, AV_CODEC_ID_HEVC, flags) == 0);
  CHECK(packet.nb_nals == 1 && packet.nals[0].skipped_bytes == 4096);
  CHECK(packet.nals[0].skipped_bytes_pos_size >= 4096 && b.peak > b.used);
  AVBufferRef *old = av_buffer_ref(packet.rbsp.rbsp_buffer_ref);
  CHECK(old);
  size_t old_bytes = old->size;
  const uint8_t aud[] = {0, 0, 0, 3, 0x46, 1, 0x50, 0, 0, 0, 0, 0, 0, 0, 0};
  CHECK(ff_h2645_packet_split(&packet, aud, 7, NULL, 4, AV_CODEC_ID_HEVC, flags) == 0);
  CHECK(old->data[0] == 0x4e && b.used > old_bytes);
  ff_h2645_packet_uninit(&packet);
  CHECK(b.used == old_bytes);
  av_buffer_unref(&old);
  CHECK(!b.used);
  b.denied_size = 8192;
  packet.storage_hooks = &hooks;
  CHECK(ff_h2645_packet_split(&packet, input, size, NULL, 4, AV_CODEC_ID_HEVC, flags) ==
        AVERROR(ENOBUFS));
  CHECK(b.failures == 1);
  ff_h2645_packet_uninit(&packet);
  CHECK(!b.used);
  b.denied_size = 0;
  CHECK(ff_h2645_packet_split(&packet, input, size, NULL, 4, AV_CODEC_ID_HEVC, flags) == 0);
  ff_h2645_packet_uninit(&packet);
  CHECK(!b.used);
  packet.storage_hooks = NULL;
  CHECK(ff_h2645_packet_split(&packet, input, size, NULL, 4, AV_CODEC_ID_HEVC, flags) == 0);
  ff_h2645_packet_uninit(&packet);
  av_free(input);
  printf("actual escape growth/pressure/retry/RBSP old-new final owner/null controls passed\n");
}

static void parameter_sets(const char *path, const char *replacement) {
  AVFormatContext *format = NULL;
  CHECK(avformat_open_input(&format, path, NULL, NULL) == 0);
  CHECK(avformat_find_stream_info(format, NULL) == 0);
  int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
  CHECK(stream >= 0);
  AVCodecParameters *params = format->streams[stream]->codecpar;
  AVCodecContext *context = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_HEVC));
  CHECK(context);
  Budget b = {.limit = 1024 * 1024};
  AVVideoStorageHooks hooks = {.opaque = &b, .reserve = reserve};
  HEVCParamSets ps = {.storage_hooks = &hooks};
  HEVCSEI sei = {0};
  int nalff = 0, nal_length = 0;
  CHECK(ff_hevc_decode_extradata(params->extradata, params->extradata_size, &ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == 0);
  CHECK(b.validated > 0 && b.used > 0);
  const HEVCPPS *old = NULL;
  for (int i = 0; i < HEVC_MAX_PPS_COUNT; i++)
    if (ps.pps_list[i]) {
      old = ps.pps_list[i];
      break;
    }
  CHECK(old && old->sps);
  const HEVCPPS *held = av_refstruct_ref_c(old);
  size_t initial = b.used;
  b.limit = initial + 1024;
  CHECK(ff_hevc_decode_extradata(params->extradata, params->extradata_size, &ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == AVERROR(ENOBUFS));
  CHECK(ps.pps_list[old->pps_id] == old && b.used == initial);
  b.limit = 1024 * 1024;
  b.max_width = old->sps->width - 1;
  CHECK(ff_hevc_decode_extradata(params->extradata, params->extradata_size, &ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == AVERROR(ENOTSUP));
  CHECK(ps.pps_list[old->pps_id] == old && b.used == initial);
  b.max_width = 0;
  b.reject_profile = old->sps->ptl.general_ptl.profile_idc;
  CHECK(ff_hevc_decode_extradata(params->extradata, params->extradata_size, &ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == AVERROR(ENOTSUP));
  CHECK(ps.pps_list[old->pps_id] == old && b.used == initial);
  b.reject_profile = 0;
  AVFormatContext *changed = NULL;
  CHECK(avformat_open_input(&changed, replacement, NULL, NULL) == 0);
  CHECK(avformat_find_stream_info(changed, NULL) == 0);
  AVCodecParameters *candidate = changed->streams[0]->codecpar;
  const HEVCSPS *sps = old->sps;
  size_t area = (size_t)sps->ctb_width * sps->ctb_height;
  size_t maps = (old->num_tile_columns + 1) * sizeof(*old->col_bd) +
                (old->num_tile_rows + 1) * sizeof(*old->row_bd) +
                sps->ctb_width * sizeof(*old->col_idxX) +
                area * (sizeof(*old->ctb_addr_rs_to_ts) + sizeof(*old->ctb_addr_ts_to_rs) +
                        sizeof(*old->tile_id)) +
                (sps->tb_mask + 2) * (sps->tb_mask + 2) * sizeof(*old->min_tb_addr_zs_tab) +
                old->num_tile_columns * old->num_tile_rows * sizeof(*old->tile_pos_rs) +
                old->num_tile_columns * sizeof(*old->column_width) +
                old->num_tile_rows * sizeof(*old->row_height);
  b.denied_size = maps;
  CHECK(ff_hevc_decode_extradata(candidate->extradata, candidate->extradata_size, &ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == AVERROR(ENOBUFS));
  CHECK(ps.pps_list[old->pps_id] == old && b.used == initial);
  b.denied_size = 0;
  CHECK(ff_hevc_decode_extradata(candidate->extradata, candidate->extradata_size, &ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == 0);
  CHECK(ps.pps_list[old->pps_id] != old && b.used > initial);
  avformat_close_input(&changed);
  ff_hevc_reset_sei(&sei);
  ff_hevc_ps_uninit(&ps);
  CHECK(b.used > 0 && held->sps->width == params->width);
  av_refstruct_unref(&held);
  CHECK(!b.used);
  avcodec_free_context(&context);
  avformat_close_input(&format);
  printf("actual parameter-set admission/parsed fact refusal/rollback/retained cohort/final "
         "release passed\n");
}

static void sei_ownership(void) {
  Budget b = {.limit = 4096};
  AVVideoStorageHooks hooks = {.opaque = &b, .reserve = reserve};
  H2645SEI source = {0}, copied = {0};
  source.unregistered.storage_hooks = &hooks;
  uint8_t payload[32];
  memset(payload, 0x55, sizeof(payload));
  GetByteContext bytes;
  bytestream2_init(&bytes, payload, sizeof(payload));
  GetBitContext bits;
  CHECK(init_get_bits8(&bits, payload, sizeof(payload)) == 0);
  CHECK(ff_h2645_sei_message_decode(&source, SEI_TYPE_USER_DATA_UNREGISTERED, AV_CODEC_ID_HEVC,
                                    &bits, &bytes, NULL) >= 0);
  CHECK(source.unregistered.nb_buf_ref == 1 && b.used == 8 + sizeof(payload) + 1);
  CHECK(ff_h2645_sei_ctx_replace(&copied, &source) == 0);
  CHECK(copied.unregistered.storage_hooks == &hooks);
  CHECK(b.used == 16 + sizeof(payload) + 1);
  b.limit = b.used;
  CHECK(ff_h2645_sei_ctx_replace(&copied, &source) == AVERROR(ENOBUFS));
  CHECK(!copied.unregistered.nb_buf_ref && source.unregistered.nb_buf_ref == 1);
  ff_h2645_sei_reset(&copied);
  b.limit = 4096;
  CHECK(ff_h2645_sei_ctx_replace(&copied, &source) == 0);
  AVFrame *frame = av_frame_alloc();
  CHECK(frame);
  AVCodecContext *context = avcodec_alloc_context3(NULL);
  CHECK(context);
  H2645VUI vui = {0};
  CHECK(ff_h2645_sei_to_frame(frame, &source, AV_CODEC_ID_HEVC, context, &vui, 8, 8, 0) == 0);
  AVFrameSideData *side = av_frame_get_side_data(frame, AV_FRAME_DATA_SEI_UNREGISTERED);
  CHECK(side && side->size == sizeof(payload) && side->data[0] == 0x55);
  ff_h2645_sei_reset(&source);
  ff_h2645_sei_reset(&copied);
  avcodec_free_context(&context);
  CHECK(b.used == sizeof(payload) + 1 && side->data[31] == 0x55);
  b.retired_payload = side->data;
  b.payload_destructs = 1;
  av_frame_free(&frame);
  CHECK(!b.used && b.postfree_checks == 1);
  puts("SEI context-copy admission/rollback/policy/forward/producer-free/last-side-data owner "
       "passed");
}

int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  refstruct_control();
  rbsp_control();
  parameter_sets(argv[1], argv[2]);
  sei_ownership();
  return 0;
}
