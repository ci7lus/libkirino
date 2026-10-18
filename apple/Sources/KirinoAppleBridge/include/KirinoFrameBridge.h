/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_FRAME_BRIDGE_H
#define KIRINO_FRAME_BRIDGE_H
#include "kirino/decode.h"
#include "kirino/demux.h"
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Each successful call transfers one retained CF object. */
KirinoStatus kirino_apple_copy_pixel_buffer(const KirinoFrame *, CVPixelBufferRef *);
KirinoStatus kirino_apple_copy_audio_sample(const KirinoFrame *, CMSampleBufferRef *);
/* Independent YUV storage, without decoder frame leases. */
KirinoStatus kirino_apple_copy_video_sample(CMSampleBufferRef, size_t max_bytes,
                                            CMSampleBufferRef *, size_t *bytes);
#ifdef __cplusplus
}
#endif
#endif
