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

typedef struct {
  size_t max_pending_frames, max_pending_bytes;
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
 * The Metal backend requires IOSurface-backed NV12 in video or full range. */
KDStatus kd_create(const KDConfig *, KDProcessor **);
KDStatus kd_send(KDProcessor *, const KDFrame *);
KDStatus kd_receive(KDProcessor *, KDOutput **);
KDStatus kd_drain(KDProcessor *);
void kd_reset(KDProcessor *, uint64_t epoch);
void kd_destroy(KDProcessor *);
const KDFrame *kd_output_view(const KDOutput *);
void kd_output_retain(KDOutput *);
void kd_output_release(KDOutput *);
#ifdef __cplusplus
}
#endif
#endif
