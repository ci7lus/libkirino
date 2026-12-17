/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DEINTERLACE_H
#define KIRINO_DEINTERLACE_H
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { KD_OK, KD_AGAIN, KD_END, KD_UNSUPPORTED, KD_INVALID, KD_LIMIT, KD_FAILED } KDStatus;

typedef enum { KD_PROGRESSIVE, KD_TOP_FIRST, KD_BOTTOM_FIRST, KD_UNKNOWN } KDFieldOrder;

typedef struct {
  CVPixelBufferRef buffer;
  CMTime pts, duration;
  uint64_t epoch;
  KDFieldOrder order;
} KDFrame;

/* Each algorithm selects a backend. */
typedef enum { KD_ALGORITHM_YADIF, KD_ALGORITHM_BWDIF } KDAlgorithm;

/* Outputs for one interlaced input. Progressive input always produces one
 * output covering its own interval. */
typedef enum {
  KD_OUTPUT_PER_FIELD, /* Two outputs, each covering half the input interval. */
  KD_OUTPUT_PER_FRAME  /* One output covering the whole input interval, built
                          from the first field. */
} KDOutputRate;

typedef struct {
  KDAlgorithm algorithm;
  KDOutputRate rate;
} KDMethod;

/* Zero values select 32 output slots, 128 MiB and YADIF per field. */
typedef struct {
  size_t max_pending_frames, max_pending_bytes;
  KDMethod method;
} KDConfig;
typedef struct KDProcessor KDProcessor;
typedef struct KDOutput KDOutput;
/* One worker per processor. A successful send retains its input; other results
 * do not consume it. Received outputs are caller-owned and remain valid after
 * reset/destroy. Treat pixel data and attachments as immutable while retained.
 * Drain forbids further send until reset. UNKNOWN order is unsupported.
 * Dimensions, pixel format, color, SAR, aperture or chroma-location changes
 * return UNSUPPORTED without consuming the input. Reset history, then resend.
 * PTS and positive duration must be numeric; unknown duration is INVALID.
 * Both methods accept IOSurface-backed NV12 in video or full range. BWDIF
 * also accepts the bridge's Metal-backed 8-bit planar 4:2:0 input.
 * An unknown method is INVALID and creates nothing. The method is fixed for the
 * processor; reset keeps it. */
#pragma GCC visibility push(hidden)
KDStatus kd_create(const KDConfig *, KDProcessor **);
KDStatus kd_send(KDProcessor *, const KDFrame *);
KDStatus kd_receive(KDProcessor *, KDOutput **);
KDStatus kd_drain(KDProcessor *);
void kd_reset(KDProcessor *, uint64_t epoch);
void kd_destroy(KDProcessor *);
const KDFrame *kd_output_view(const KDOutput *);
void kd_output_retain(KDOutput *);
void kd_output_release(KDOutput *);
#pragma GCC visibility pop
#ifdef __cplusplus
}
#endif
#endif
