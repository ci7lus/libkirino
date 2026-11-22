/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DECODE_H
#define KIRINO_DECODE_H
#include "catalog.h"
#include "timing.h"
#include "types.h"
#include "video_budget.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoDecoder KirinoDecoder;
typedef struct KirinoFrame KirinoFrame;

typedef enum {
  KIRINO_DECODE_SOFTWARE,
  KIRINO_DECODE_PREFER_HARDWARE,
  KIRINO_DECODE_REQUIRE_HARDWARE
} KirinoDecodePath;

typedef enum { KIRINO_AAC_DEFAULT, KIRINO_AAC_MAIN, KIRINO_AAC_SUB } KirinoAACSelection;

typedef struct {
  KirinoDecodePath video_path;
  KirinoAACSelection aac_selection; /* DEFAULT preserves both source channels. */
  uint64_t epoch;
  size_t max_packet_bytes, max_frame_bytes; /* Zero selects bounded defaults. */
  KirinoVideoBudget *video_budget;          /* Borrowed at create; shared state retained. */
} KirinoDecodeConfig;

typedef enum {
  KIRINO_DECODE_REASON_NONE,
  KIRINO_DECODE_CODEC_UNAVAILABLE,
  KIRINO_DECODE_PROFILE_UNSUPPORTED,
  KIRINO_DECODE_HARDWARE_UNAVAILABLE,
  KIRINO_DECODE_PIXEL_FORMAT_UNSUPPORTED,
  KIRINO_DECODE_RESOURCE_LIMIT,
  KIRINO_DECODE_ALLOCATION_FAILED
} KirinoDecodeReason;

typedef struct {
  KirinoDecodeReason reason;
  int32_t native_code;
  bool input_consumed;
} KirinoDecodeFailure;

typedef enum {
  KIRINO_PIXEL_UNKNOWN,
  KIRINO_PIXEL_YUV420P,
  KIRINO_PIXEL_NV12,
  KIRINO_PIXEL_BGRA,
  KIRINO_PIXEL_HARDWARE,
  KIRINO_PIXEL_YUV420P10LE,
  KIRINO_PIXEL_P010LE
} KirinoPixelFormat;

typedef enum {
  KIRINO_SAMPLE_UNKNOWN,
  KIRINO_SAMPLE_F32,
  KIRINO_SAMPLE_S16,
  KIRINO_SAMPLE_S32,
  KIRINO_SAMPLE_F64,
  KIRINO_SAMPLE_U8
} KirinoSampleFormat;

typedef enum {
  KIRINO_FIELD_UNKNOWN,
  KIRINO_FIELD_PROGRESSIVE,
  KIRINO_FIELD_TOP_FIRST,
  KIRINO_FIELD_BOTTOM_FIRST
} KirinoFieldOrder;

typedef enum { KIRINO_RANGE_UNKNOWN, KIRINO_RANGE_LIMITED, KIRINO_RANGE_FULL } KirinoColourRange;

typedef enum {
  KIRINO_LAYOUT_UNKNOWN,
  KIRINO_LAYOUT_MONO,
  KIRINO_LAYOUT_STEREO,
  KIRINO_LAYOUT_5_1_BACK,
  KIRINO_LAYOUT_5_1_SIDE,
  KIRINO_LAYOUT_CUSTOM,
  KIRINO_LAYOUT_22_2 /* ARIB 22.2; channel_order gives the decoded order. */
} KirinoAudioLayout;

typedef struct {
  const uint8_t *data;
  size_t size;
  int32_t stride;
} KirinoPlaneView;

typedef struct {
  KirinoMediaKind kind;
  KirinoSourcePosition source_position;
  KirinoTime pts, duration, source_pts, source_dts, source_duration;
  uint64_t epoch, format_id;
  bool pts_estimated, duration_estimated;
  bool hardware;
  int32_t width, height, bit_depth;
  KirinoPixelFormat pixel_format;
  KirinoFieldOrder field_order;
  int32_t sar_num, sar_den; /* Both zero when unknown. */
  KirinoColourRange colour_range;
  int32_t colour_primaries, colour_transfer, colour_matrix; /* ISO identifiers; -1 unknown. */
  KirinoChromaLocation chroma_location;
  int32_t sample_rate, channels, sample_count;
  KirinoSampleFormat sample_format;
  bool planar;
  KirinoAudioLayout audio_layout;
  const KirinoAudioChannel *channel_order;
  const KirinoPlaneView *planes;
  size_t plane_count;
} KirinoFrameView;

typedef enum {
  KIRINO_VIDEO_DECODE_UNKNOWN,
  KIRINO_VIDEO_DECODE_SOFTWARE,
  KIRINO_VIDEO_DECODE_HARDWARE
} KirinoVideoDecodeMode;

typedef struct {
  KirinoTrackID track;
  KirinoCodec codec;
  uint64_t configuration_revision, epoch, format_id;
  KirinoCodecMetadata codec_metadata;
  KirinoFrameRateMetadata nominal_frame_rate;
  int32_t bit_depth; /* Video only, zero when unknown. */
  KirinoFieldOrder field_order;
  KirinoVideoDecodeMode video_decode_mode;
} KirinoDecodedTrackFormat;

typedef enum {
  KIRINO_MIX_DEFAULT,  /* Nothing signalled in this decoder scope; defaults apply. */
  KIRINO_MIX_SIGNALLED /* Coefficients carried by this or an earlier block. */
} KirinoMixOrigin;

/* Effective broadcaster downmix after the block that produced the frame.
 * Surround: 22.2 to 5.1 per ARIB STD-B32 v3.5 Part 2 6.2.3(3)(d), indices
 * dmix_c/d/e/f/g/l and linear gains g1..g6. Signalled indices apply only as a
 * complete set whose gains B32 prints. A set with any other index is not
 * applied: surround_unapplied becomes true and the indices, gains and origin
 * stay those last applied in this decoder scope, the 6.2.3(3)(d) defaults when
 * nothing was applied yet, so every frame stays convertible. The next applied
 * set clears it.
 * Stereo: 5.1 to 2 per ARIB STD-B21 6.2.1(7-1), Lt = L + center*C +
 * surround*Ls; LFE does not contribute. A 22.2 source reaches stereo through
 * the surround mix first. The revision changes whenever any field changes,
 * including coefficient-only changes under an unchanged format_id. Decoder
 * reset and a change of decoded layout return both mixes to their defaults. */
typedef struct {
  uint64_t revision;
  KirinoMixOrigin surround_origin;
  bool surround_unapplied;
  uint8_t surround_index[6];
  float surround_gain[6];
  KirinoMixOrigin stereo_origin;
  float stereo_center, stereo_surround;
} KirinoAudioMix;

/* Single-threaded per handle. Track/config bytes are copied at creation.
 * For packets from a demux, create the decoder with kirino_packet_run(packet)->track
 * and that run's epoch. Recreate it when the packet's acquired track, observation
 * or configuration revision changes, including after a seek.
 * OK retains the data needed by the decoder; the caller keeps its packet reference.
 * AGAIN leaves the input unconsumed.
 * Drain may return AGAIN: receive pending frames, then retry it. Receive OK
 * transfers an owned frame. INVALID_DATA is local and recoverable; resources
 * and unsupported formats have distinct statuses. Stale packet epochs return
 * CANCELLED; stale native output tokens are rejected as well. Reset drops
 * pending codec output within the original configuration, without rebinding the
 * decoder or invalidating owned frames. Hardware surfaces
 * have no CPU planes; native access belongs to an Apple adapter. */
KirinoStatus kirino_decoder_create(const KirinoTrackView *, const KirinoDecodeConfig *,
                                   KirinoDecoder **, KirinoDecodeFailure *);
KirinoDecodeFailure kirino_decoder_failure(const KirinoDecoder *);
/* Copies the latest successfully received format without advancing the decoder.
 * AGAIN means there is no observation in the current decoder epoch. */
KirinoStatus kirino_decoder_format(const KirinoDecoder *, KirinoDecodedTrackFormat *);
KirinoStatus kirino_decoder_send(KirinoDecoder *, const KirinoPacket *);
KirinoStatus kirino_decoder_receive(KirinoDecoder *, KirinoFrame **);
KirinoStatus kirino_decoder_drain(KirinoDecoder *);
void kirino_decoder_reset(KirinoDecoder *, uint64_t epoch);
void kirino_decoder_destroy(KirinoDecoder *);
const KirinoFrameView *kirino_frame_view(const KirinoFrame *);
/* Borrowed from this owned frame; absent provenance returns no evidence. */
KirinoClockStamp kirino_frame_clock_stamp(const KirinoFrame *);
/* Audio frames only; the snapshot is immutable for the frame's lifetime. */
KirinoStatus kirino_frame_audio_mix(const KirinoFrame *, KirinoAudioMix *);
void kirino_frame_retain(KirinoFrame *);
void kirino_frame_release(KirinoFrame *);
#ifdef __cplusplus
}
#endif
#endif
