/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_FRAME_BRIDGE_H
#define KIRINO_FRAME_BRIDGE_H
#include "KirinoFailureDetail.h"
#include "kirino/decode.h"
#include "kirino/demux.h"
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoAppleVideoConverter KirinoAppleVideoConverter;
/* Single-threaded per handle. Reset and destroy accept null and leave all
 * previously transferred pixel buffers valid. */
KirinoStatus kirino_apple_video_converter_create(KirinoVideoBudget *, KirinoAppleVideoConverter **);
void kirino_apple_video_converter_reset(KirinoAppleVideoConverter *);
void kirino_apple_video_converter_destroy(KirinoAppleVideoConverter *);
/* Each successful copy transfers one retained CF object. */
KirinoStatus kirino_apple_video_converter_copy_pixel_buffer(KirinoAppleVideoConverter *,
                                                            const KirinoFrame *, CVPixelBufferRef *,
                                                            KirinoAppleFailureDetail *);

typedef enum {
  KIRINO_APPLE_AUDIO_DIRECT,   /* Decoded channels with their own labels. */
  KIRINO_APPLE_AUDIO_SURROUND, /* At most 5.1: 22.2 uses the frame's B32 mix. */
  KIRINO_APPLE_AUDIO_STEREO    /* At most 2: 5.1 and 22.2 use the frame's mix. */
} KirinoAppleAudioOutput;

/* Each successful call transfers one retained CF object. Downmixed output is
 * labelled 32-bit float PCM, clipped to full scale with nonfinite samples as
 * zero; layouts without a defined downmix to the target are UNSUPPORTED.
 * Sources already within the target pass through unchanged. */
KirinoStatus kirino_apple_copy_audio_sample(const KirinoFrame *, KirinoAppleAudioOutput,
                                            CMSampleBufferRef *, KirinoAppleFailureDetail *);
/* Worst-case new payload plus timing/size workspace, independent of gain.
 * Performs no payload allocation. The immutable source must match supply. */
KirinoStatus kirino_apple_audio_copy_cost(CMSampleBufferRef, size_t *bytes);
/* Packed native-endian PCM. max_bytes bounds the new payload and timing
 * workspace; the source and its format remain unchanged. Nonfinite float
 * samples become zero. Values above unity clip to the sample range. */
KirinoStatus kirino_apple_audio_copy_with_gain(CMSampleBufferRef, float gain, size_t max_bytes,
                                               CMSampleBufferRef *, uint64_t *nonfinite_count);
/* Metal composition target. Fill both planes before use. A resized target uses
 * square pixels, a scaled clean aperture and centered chroma. */
KirinoStatus kirino_apple_create_video_destination(CMSampleBufferRef, CMVideoDimensions,
                                                   size_t max_bytes, CMSampleBufferRef *,
                                                   size_t *bytes);
/* Independent YUV storage, without decoder frame leases. */
KirinoStatus kirino_apple_copy_video_sample(CMSampleBufferRef, KirinoVideoBudget *,
                                            size_t max_bytes, CMSampleBufferRef *, size_t *bytes);
#ifdef __cplusplus
}
#endif
#endif
