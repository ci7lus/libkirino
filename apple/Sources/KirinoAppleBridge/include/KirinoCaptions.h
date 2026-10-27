/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_APPLE_CAPTIONS_H
#define KIRINO_APPLE_CAPTIONS_H
#include <CoreGraphics/CGImage.h>
#include <kirino/caption.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoAppleCaptions KirinoAppleCaptions;

typedef struct {
  uint64_t fed, rejected, selections;
  KirinoStatus last_status;
} KirinoAppleCaptionStats;

/* Feed and snapshot capture serialize independently of raster. */
KirinoStatus kirino_apple_captions_create(const KirinoCaptionConfig *, KirinoAppleCaptions **);
KirinoStatus kirino_apple_captions_feed(KirinoAppleCaptions *, const KirinoPacket *);
KirinoStatus kirino_apple_captions_feed_at(KirinoAppleCaptions *, const KirinoPacket *,
                                           const KirinoCaptionFeedClock *);
KirinoStatus kirino_apple_captions_update_clock(KirinoAppleCaptions *,
                                                const KirinoCaptionFeedClock *);
KirinoStatus kirino_apple_captions_select(KirinoAppleCaptions *, const KirinoCaptionSelection *,
                                          KirinoTime, KirinoCaptionSnapshot **);
KirinoStatus kirino_apple_captions_content_cursor(KirinoAppleCaptions *,
                                                  const KirinoCaptionSelection *, KirinoTime,
                                                  KirinoCaptionContentCursor *);
/* The caller supplies the store's native epoch and common playback time. */
KirinoStatus kirino_apple_captions_advance(KirinoAppleCaptions *, KirinoTime);
KirinoCaptionConfig kirino_apple_captions_identity(KirinoAppleCaptions *);
KirinoStatus kirino_apple_captions_render(KirinoAppleCaptions *, KirinoTime, int32_t width,
                                          int32_t height, KirinoCaptionImage **);
KirinoAppleCaptionStats kirino_apple_captions_stats(KirinoAppleCaptions *);
void kirino_apple_captions_retain(KirinoAppleCaptions *);
void kirino_apple_captions_release(KirinoAppleCaptions *);
/* Provider retains the native image and its payload reservation; no pixel copy.
 */
CGImageRef kirino_apple_caption_copy_region_image(KirinoCaptionImage *, size_t) CF_RETURNS_RETAINED;
#ifdef __cplusplus
}
#endif
#endif
