/* SPDX-License-Identifier: MPL-2.0 */
#include "libavcodec/avcodec.h"
#include "libavcodec/h2645_parse.h"
#include "libavcodec/hevc/parse.h"
#include "libavformat/avformat.h"
#include "libavutil/mem.h"
#include "libavutil/refstruct.h"
#include <limits.h>
#include <malloc/malloc.h>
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
  size_t used, peak, limit, denied_size, reserves, failures, allocation_failures;
  size_t attempts, refuse_at;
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
  b->attempts++;
  if (b->attempts == b->refuse_at || request->bytes > b->limit - b->used ||
      (b->denied_size && request->bytes == b->denied_size)) {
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
  CHECK(escapes >= 0 && escapes <= (INT_MAX - 7) / 4);
  int nal = 2 + escapes * 4 + 1;
  uint8_t *input = av_mallocz((size_t)nal + 4 + AV_INPUT_BUFFER_PADDING_SIZE);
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

#include "libavcodec/hevc/hevcdec.h"
#include "libavcodec/internal.h"
#include "libavcodec/vt_internal.h"
static Budget *vt_probe_budget;
static unsigned vt_unadmitted_allocations;
static int vt_fail_next_malloc;
static size_t vt_first_malloc_size;
static void *vt_free_target;
static size_t vt_live_bytes, vt_peak_bytes;

static void *vt_probe_track(void *pointer) {
  vt_live_bytes += malloc_size(pointer);
  if (vt_live_bytes > vt_peak_bytes)
    vt_peak_bytes = vt_live_bytes;
  return pointer;
}

static void *vt_probe_mallocz(size_t size) { return vt_probe_track(av_mallocz(size)); }

static void *vt_probe_malloc(size_t size) {
  if (vt_probe_budget && !vt_probe_budget->used)
    vt_unadmitted_allocations++;
  if (!vt_first_malloc_size)
    vt_first_malloc_size = size;
  if (vt_fail_next_malloc) {
    vt_fail_next_malloc = 0;
    return NULL;
  }
  return vt_probe_track(av_malloc(size));
}

static CFDataRef vt_probe_data(CFAllocatorRef allocator, const UInt8 *bytes, CFIndex length) {
  if (vt_probe_budget && !vt_probe_budget->used)
    vt_unadmitted_allocations++;
  return CFDataCreate(allocator, bytes, length);
}

static void vt_probe_free(void *pointer) {
  if (pointer && pointer == vt_free_target) {
    CHECK(vt_probe_budget && vt_probe_budget->used);
    vt_probe_budget->retired_payload = pointer;
    vt_probe_budget->payload_destructs = 1;
    vt_free_target = NULL;
  }
  vt_live_bytes -= malloc_size(pointer);
  av_free(pointer);
}

static void vt_probe_freep(void *address) {
  void *pointer;
  memcpy(&pointer, address, sizeof(pointer));
  memset(address, 0, sizeof(pointer));
  vt_probe_free(pointer);
}

#define av_malloc vt_probe_malloc
#define av_mallocz vt_probe_mallocz
#define av_freep vt_probe_freep
#define av_free vt_probe_free
#define CFDataCreate vt_probe_data
#include "libavcodec/videotoolbox.c"
#undef CFDataCreate
#undef av_freep
#undef av_free
#undef av_malloc
#undef av_mallocz

static void vt_actual_allocation_failed(void *opaque) { ((Budget *)opaque)->allocation_failures++; }

static void vt_refusal(const char *path, int bitstream, int malloc_failure) {
  AVFormatContext *format = NULL;
  CHECK(avformat_open_input(&format, path, NULL, NULL) == 0);
  CHECK(avformat_find_stream_info(format, NULL) == 0);
  AVCodecParameters *params = format->streams[0]->codecpar;
  AVCodecContext *context = avcodec_alloc_context3(NULL);
  CHECK(context);
  HEVCContext *hevc = av_mallocz(sizeof(*hevc));
  CHECK(hevc);
  VTContext vt = {0};
  AVCodecInternal internal = {.hwaccel_priv_data = &vt};
  context->internal = &internal;
  context->priv_data = hevc;
  context->codec_id = AV_CODEC_ID_HEVC;
  int nalff = 0, nal_length = 0;
  HEVCSEI sei = {0};
  CHECK(ff_hevc_decode_extradata(params->extradata, params->extradata_size, &hevc->ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == 0);
  hevc->pps = hevc->ps.pps_list[0];
  CHECK(hevc->pps);
  Budget b = {.limit = malloc_failure ? 1024 * 1024 : 0};
  AVVideoStorageHooks hooks = {
      .opaque = &b, .reserve = reserve, .allocation_failed = vt_actual_allocation_failed};
  context->video_storage = &hooks;
  vt_probe_budget = &b;
  vt_unadmitted_allocations = 0;
  vt_fail_next_malloc = malloc_failure;
  if (bitstream) {
    const uint8_t payload[16] = {0x26, 1, 2, 3};
    int result = videotoolbox_common_decode_slice(context, payload, sizeof(payload));
    fprintf(stderr,
            "VT bitstream refusal result=%d preadmission_allocations=%u used=%zu failures=%zu\n",
            result, vt_unadmitted_allocations, b.used, b.failures);
    CHECK(result == (malloc_failure ? AVERROR(ENOMEM) : AVERROR(ENOBUFS)) && !vt.bitstream &&
          !vt.allocated_size);
  } else {
    CFDataRef data = ff_videotoolbox_hvcc_extradata_create(context);
    fprintf(stderr,
            "VT config refusal returned=%d preadmission_allocations=%u used=%zu failures=%zu\n",
            !!data, vt_unadmitted_allocations, b.used, b.failures);
    if (data)
      CFRelease(data);
    CHECK(!data);
  }
  CHECK(!vt_unadmitted_allocations && !b.used && !vt_fail_next_malloc);
  CHECK(b.failures == !malloc_failure && b.allocation_failures == malloc_failure);
  if (malloc_failure)
    CHECK(b.reserves == 1);
  vt_probe_budget = NULL;
  ff_hevc_reset_sei(&sei);
  ff_hevc_ps_uninit(&hevc->ps);
  av_free(hevc);
  context->internal = NULL;
  context->priv_data = NULL;
  avcodec_free_context(&context);
  avformat_close_input(&format);
  printf("VT %s %s/rollback/native notification passed\n",
         bitstream ? "bitstream" : "configuration",
         malloc_failure ? "actual malloc failure" : "initial refusal before allocation");
}

static void vt_allocator_control(void) {
  Budget b = {.limit = VT_STORAGE_OBJECT_OVERHEAD + 63};
  AVVideoStorageHooks hooks = {
      .opaque = &b, .reserve = reserve, .allocation_failed = vt_actual_allocation_failed};
  AVCodecContext *context = avcodec_alloc_context3(NULL);
  CHECK(context);
  context->video_storage = &hooks;
  vt_live_bytes = 0;
  CHECK(!videotoolbox_allocator_create(context, 64) && b.failures == 1);
  CHECK(!videotoolbox_allocator_create(context, SIZE_MAX) && b.failures == 1);
  CHECK(!b.used && !vt_live_bytes && !b.allocation_failures);
  b.limit++;
  CFAllocatorRef allocator = videotoolbox_allocator_create(context, 64);
  CHECK(allocator && b.used == b.limit);
  size_t reserves = b.reserves;
  uint8_t *old = CFAllocatorAllocate(allocator, 32, 0);
  CHECK(old);
  memset(old, 0x5a, 32);
  uint8_t *grown = CFAllocatorReallocate(allocator, old, 64, 0);
  CHECK(grown && grown[0] == 0x5a && grown[31] == 0x5a);
  vt_fail_next_malloc = 1;
  CHECK(!CFAllocatorReallocate(allocator, grown, 128, 0) && !vt_fail_next_malloc);
  CHECK(grown[31] == 0x5a);
  uint8_t *shrunk = CFAllocatorReallocate(allocator, grown, 8, 0);
  CHECK(shrunk && shrunk[7] == 0x5a);
  CFAllocatorDeallocate(allocator, shrunk);
  CHECK(b.used == b.limit && b.reserves == reserves && vt_live_bytes);
  CFRelease(allocator);
  CHECK(!b.used && !vt_live_bytes);
  avcodec_free_context(&context);
  puts("CF allocator admission refusal/reallocation/final credit controls passed");
}

static CMVideoFormatDescriptionRef vt_make_format(AVCodecContext *context, const uint8_t *bytes,
                                                  size_t size) {
  CFDataRef data = videotoolbox_data_create(context, bytes, size);
  if (!data)
    return NULL;
  const void *atom = CFSTR("hvcC"), *value = data;
  CFDictionaryRef atoms = CFDictionaryCreate(NULL, &atom, &value, 1, &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
  const void *key = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
  value = atoms;
  CFDictionaryRef extensions = CFDictionaryCreate(
      NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CHECK(atoms && extensions);
  CMVideoFormatDescriptionRef format =
      videotoolbox_format_desc_create(context, kCMVideoCodecType_HEVC, extensions, 3840, 2160);
  CFRelease(extensions);
  CFRelease(atoms);
  CFRelease(data);
  return format;
}

/* CoreFoundation traps on allocation refusal inside a CF object, so the budget may only refuse
 * before creation, and a retained object must keep allocating after its decoder is gone. */
static void vt_format_lifetime(size_t size) {
  Budget b = {.limit = 1024 * 1024};
  AVVideoStorageHooks *hooks = av_mallocz(sizeof(*hooks));
  AVCodecContext *context = avcodec_alloc_context3(NULL);
  uint8_t *bytes = av_malloc(size);
  CHECK(hooks && context && bytes);
  memset(bytes, 1, size);
  hooks->opaque = &b;
  hooks->reserve = reserve;
  hooks->allocation_failed = vt_actual_allocation_failed;
  context->video_storage = hooks;
  vt_live_bytes = vt_peak_bytes = 0;
  CMVideoFormatDescriptionRef format = NULL;
  size_t refusals = 0;
  while (!format) {
    b.attempts = 0;
    b.refuse_at = refusals + 1;
    size_t failures = b.failures;
    format = vt_make_format(context, bytes, size);
    if (!format) {
      CHECK(b.failures == failures + 1 && !b.used && !vt_live_bytes && !b.allocation_failures);
      refusals++;
    }
  }
  CHECK(refusals == 2 && b.used);
  avcodec_free_context(&context);
  memset(hooks, 0xaa, sizeof(*hooks));
  av_free(hooks);
  av_free(bytes);
  size_t held = b.used;
  vt_peak_bytes = vt_live_bytes;
  CFStringRef description = CFCopyDescription(format);
  CHECK(description && CFStringGetLength(description) > 0);
  CFRelease(description);
  fprintf(stderr, "VT format extradata=%zu admitted=%zu live=%zu peak=%zu\n", size, held,
          vt_live_bytes, vt_peak_bytes);
  CHECK(b.used == held && vt_peak_bytes <= held);
  CFRelease(format);
  CHECK(!b.used && !vt_live_bytes);
  printf("VT format extradata=%zu admission refusal/late description/final credit passed\n", size);
}

static void vt_hardware_status(void *opaque, int hardware) {}

static uint8_t *owned_pps_zero_as_one(const HEVCPPS *pps, unsigned *size) {
  CHECK(pps->data_size > 2 && (pps->data[2] & 0x80));
  unsigned stop = pps->data_size * 8;
  while (stop > 16 && !(pps->data[(stop - 1) / 8] & (1u << (7 - (stop - 1) % 8))))
    stop--;
  CHECK(stop > 17);
  unsigned bits = stop + 2, bytes = (bits + 7) / 8;
  uint8_t *adapted = av_mallocz((size_t)bytes + AV_INPUT_BUFFER_PADDING_SIZE);
  CHECK(adapted);
  memcpy(adapted, pps->data, 2);
  adapted[2] = 0x40;
  for (unsigned n = 17; n < stop; ++n)
    if (pps->data[n / 8] & (1u << (7 - n % 8)))
      adapted[(n + 2) / 8] |= 1u << (7 - (n + 2) % 8);
  *size = bytes;
  return adapted;
}

static void vt_current_owners(const char *path) {
  AVFormatContext *format = NULL;
  CHECK(avformat_open_input(&format, path, NULL, NULL) == 0);
  CHECK(avformat_find_stream_info(format, NULL) == 0);
  AVCodecParameters *params = format->streams[0]->codecpar;
  AVCodecContext *context = avcodec_alloc_context3(NULL);
  CHECK(context);
  HEVCContext *hevc = av_mallocz(sizeof(*hevc));
  CHECK(hevc);
  VTContext vt = {0};
  AVCodecInternal internal = {.hwaccel_priv_data = &vt};
  context->internal = &internal;
  context->priv_data = hevc;
  context->codec_id = AV_CODEC_ID_HEVC;
  context->width = params->width;
  context->height = params->height;
  int nalff = 0, nal_length = 0;
  HEVCSEI sei = {0};
  CHECK(ff_hevc_decode_extradata(params->extradata, params->extradata_size, &hevc->ps, &sei, &nalff,
                                 &nal_length, 0, 0, context) == 0);
  hevc->pps = hevc->ps.pps_list[0];
  CHECK(hevc->pps);
  Budget b = {.limit = 1024 * 1024};
  AVVideoStorageHooks hooks = {
      .opaque = &b, .reserve = reserve, .hardware_status = vt_hardware_status};
  context->video_storage = &hooks;
  vt_probe_budget = &b;
  vt_first_malloc_size = 0;
  CFDataRef first = ff_videotoolbox_hvcc_extradata_create(context);
  CHECK(first);
  CFIndex first_size = CFDataGetLength(first);
  CHECK(vt_first_malloc_size == first_size && b.used > first_size);
  size_t first_credit = b.used;
  CFAllocatorRef held_allocator = CFRetain(CFGetAllocator(first));
  const HEVCPPS *pps = hevc->pps;
  unsigned bytes;
  uint8_t *adapted = owned_pps_zero_as_one(pps, &bytes);
  int escaped = escape_ps(NULL, adapted, bytes);
  CHECK(escaped > 0 && escaped <= INT_MAX - 4);
  uint8_t *input = av_mallocz(4 + (size_t)escaped + AV_INPUT_BUFFER_PADDING_SIZE);
  CHECK(input);
  input[3] = 1;
  CHECK(escape_ps(input + 4, adapted, bytes) == escaped);
  context->video_storage = NULL;
  CHECK(ff_hevc_decode_extradata(input, 4 + escaped, &hevc->ps, &sei, &nalff, &nal_length, 0, 0,
                                 context) == 0);
  CHECK(hevc->ps.pps_list[0] == pps && hevc->ps.pps_list[1]);
  CHECK(hevc->ps.pps_list[1]->sps == pps->sps && hevc->ps.pps_list[1]->pps_id == 1);
  context->video_storage = &hooks;
  av_free(input);
  av_free(adapted);
  vt_first_malloc_size = 0;
  CFDataRef second = ff_videotoolbox_hvcc_extradata_create(context);
  CHECK(second);
  CFIndex second_size = CFDataGetLength(second);
  CHECK(second_size > first_size && vt_first_malloc_size == second_size);
  CHECK(b.used > first_credit && CFDataGetLength(first) == first_size);
  HEVCParamSets verified = {0};
  HEVCSEI verify_sei = {0};
  context->video_storage = NULL;
  CHECK(ff_hevc_decode_extradata(CFDataGetBytePtr(second), CFDataGetLength(second), &verified,
                                 &verify_sei, &nalff, &nal_length, 0, 0, context) == 0);
  CHECK(verified.pps_list[0] && verified.pps_list[1]);
  ff_hevc_ps_uninit(&verified);
  ff_hevc_reset_sei(&verify_sei);
  context->video_storage = &hooks;
  size_t held_configuration_credit = b.used;
  uint8_t payload[128];
  memset(payload, 0x5a, sizeof(payload));
  CHECK(videotoolbox_common_decode_slice(context, payload, 16) == 0);
  CHECK(vt.bitstream && b.used == held_configuration_credit + vt.allocated_size);
  uint8_t *old_bits = vt.bitstream;
  int old_capacity = vt.allocated_size;
  b.limit = b.used;
  CHECK(videotoolbox_common_decode_slice(context, payload, sizeof(payload)) == AVERROR(ENOBUFS));
  CHECK(vt.bitstream == old_bits && vt.allocated_size == old_capacity && vt.bitstream[4] == 0x5a);
  b.limit = 1024 * 1024;
  vt_free_target = vt.bitstream;
  b.payload_destructs = 0;
  CHECK(videotoolbox_common_decode_slice(context, payload, sizeof(payload)) == 0);
  CHECK(b.postfree_checks == 1 && b.used == held_configuration_credit + vt.allocated_size);
  vt.vt_ctx = videotoolbox_alloc_context_with_pix_fmt(AV_PIX_FMT_P010, false);
  CHECK(vt.vt_ctx);
  vt.vt_ctx->cv_pix_fmt_type = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
  CHECK(videotoolbox_start(context) == 0);
  CHECK(vt.vt_ctx->session && vt.vt_ctx->cm_fmt_desc);
  CMVideoFormatDescriptionRef held_format = CFRetain(vt.vt_ctx->cm_fmt_desc);
  size_t format_credit = VT_STORAGE_OBJECT_OVERHEAD + second_size;
  CHECK(b.used >= held_configuration_credit + vt.allocated_size + format_credit);
  size_t with_format = b.used, failures = b.failures;
  old_bits = vt.bitstream;
  old_capacity = vt.allocated_size;
  vt.reconfig_needed = true;
  b.limit = b.used;
  vt_unadmitted_allocations = 0;
  CHECK(ff_videotoolbox_common_end_frame(context, NULL) == AVERROR_EXTERNAL);
  CHECK(b.failures == failures + 1 && !vt_unadmitted_allocations);
  CHECK(!vt.vt_ctx->session && !vt.vt_ctx->cm_fmt_desc);
  CHECK(vt.bitstream == old_bits && vt.allocated_size == old_capacity && vt.bitstream[4] == 0x5a);
  fprintf(stderr,
          "VT restart usage before=%zu after=%zu standalone_config=%zu bitstream=%u "
          "format_allocator_default=%d\n",
          with_format, b.used, held_configuration_credit, vt.allocated_size,
          CFGetAllocator(held_format) == kCFAllocatorSystemDefault);
  CHECK(b.used == held_configuration_credit + vt.allocated_size + format_credit);
  CFRelease(held_format);
  CHECK(b.used == held_configuration_credit + vt.allocated_size);
  vt_free_target = vt.bitstream;
  b.payload_destructs = 0;
  ff_videotoolbox_uninit(context);
  CHECK(b.used == held_configuration_credit && b.postfree_checks == 2);
  ff_hevc_ps_uninit(&hevc->ps);
  ff_hevc_reset_sei(&sei);
  av_free(hevc);
  context->internal = NULL;
  context->priv_data = NULL;
  avcodec_free_context(&context);
  avformat_close_input(&format);
  CHECK(CFDataGetLength(first) == first_size && CFDataGetBytePtr(second)[0] == 1);
  void *late = CFAllocatorAllocate(held_allocator, 8, 0);
  CHECK(late);
  CFAllocatorDeallocate(held_allocator, late);
  CFRelease(second);
  CHECK(b.used == first_credit);
  CFRelease(first);
  CHECK(b.used == first_credit);
  CFRelease(held_allocator);
  CHECK(!b.used);
  vt_probe_budget = NULL;
  printf("actual current PPS0/1 HVCC extent=%ld->%ld, held CFData/format, bitstream "
         "growth/refusal/failed restart/final-free passed\n",
         first_size, second_size);
}

int main(int argc, char **argv) {
  if (argc == 4) {
    vt_refusal(argv[1], !strcmp(argv[3], "bitstream"), 0);
    return 0;
  }
  if (argc != 3)
    return 2;
  refstruct_control();
  rbsp_control();
  parameter_sets(argv[1], argv[2]);
  sei_ownership();
  vt_refusal(argv[1], 0, 0);
  vt_refusal(argv[1], 1, 0);
  vt_refusal(argv[1], 0, 1);
  vt_refusal(argv[1], 1, 1);
  vt_format_lifetime(128);
  vt_format_lifetime(65536);
  vt_allocator_control();
  vt_current_owners(argv[1]);
  return 0;
}
