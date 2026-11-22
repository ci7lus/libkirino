/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_APPLE_VIDEO_COLOR_H
#define KIRINO_APPLE_VIDEO_COLOR_H
#include "kirino/video_color.h"
#include <CoreVideo/CoreVideo.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Preserve declared field presence separately from the numeric CICP codes.
 * Unknown storage has zero range and bit depth; resolution rejects it. */
KirinoStatus kirino_apple_video_color_read(CVPixelBufferRef, KirinoVideoColorInput *);
/* Keep the declared source record. Replacement also clears tags that cannot
 * represent the new frame's codes exactly. */
void kirino_apple_video_color_apply(CVPixelBufferRef, KirinoVideoColorCodes, bool replace_tags);
#ifdef __cplusplus
}
#endif
#endif
