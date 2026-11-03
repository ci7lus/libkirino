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
/* Each successful call transfers one retained CF object. */
KirinoStatus kirino_apple_copy_audio_sample(const KirinoFrame *, CMSampleBufferRef *,
                                            KirinoAppleFailureDetail *);
/* Worst-case new payload plus timing/size workspace, independent of gain.
 * Performs no payload allocation. The immutable source must match supply. */
KirinoStatus kirino_apple_audio_copy_cost(CMSampleBufferRef, size_t *bytes);
/* Packed native-endian PCM. max_bytes bounds the new payload and timing
 * workspace; the source and its format remain unchanged. Nonfinite float
 * samples become zero. Values above unity clip to the sample range. */
KirinoStatus kirino_apple_audio_copy_with_gain(CMSampleBufferRef, float gain, size_t max_bytes,
                                               CMSampleBufferRef *, uint64_t *nonfinite_count);
/* Independent YUV storage, without decoder frame leases. */
KirinoStatus kirino_apple_copy_video_sample(CMSampleBufferRef, KirinoVideoBudget *,
                                            size_t max_bytes, CMSampleBufferRef *, size_t *bytes);
#ifdef __cplusplus
}
#endif
#endif
