/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_CAPTION_H
#define KIRINO_CAPTION_H
#include "timing.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoCaption KirinoCaption;
typedef struct KirinoCaptionImage KirinoCaptionImage;
typedef struct KirinoCaptionSnapshot KirinoCaptionSnapshot;
typedef struct KirinoCaptionRenderer KirinoCaptionRenderer;
typedef struct KirinoCaptionBudget KirinoCaptionBudget;

typedef enum {
  KIRINO_CAPTION_UNOBSERVED,
  KIRINO_CAPTION_PENDING,
  KIRINO_CAPTION_ABSENT,
  KIRINO_CAPTION_AVAILABLE
} KirinoCaptionState;

typedef enum {
  KIRINO_CAPTION_TIME_PES,
  KIRINO_CAPTION_TIME_OBSERVATION,
  KIRINO_CAPTION_TIME_BROADCAST
} KirinoCaptionTimeBasis;

typedef struct {
  size_t max_document_bytes, max_snapshots, max_image_bytes, max_images;
} KirinoCaptionBudgetConfig;

typedef struct {
  size_t document_bytes, snapshots, image_bytes, images;
  size_t peak_document_bytes, peak_snapshots, peak_image_bytes, peak_images;
  uint64_t discarded_pending_statements;
} KirinoCaptionUsage;

typedef struct {
  void *context;
  void (*retain)(void *);
  void (*release)(void *);
  void (*capacity_changed)(void *);
} KirinoCaptionBudgetObserver;

/* Zero limits select defaults. One serialized handle owns one component/plane.
 * Views and their shared payload remain charged until their last owner dies. */
typedef struct {
  uint64_t epoch;
  KirinoSourceID source;
  KirinoObservationID observation;
  KirinoTrackID component;
  KirinoCaptionPlane plane; /* UNKNOWN selects standalone captions. */
  bool has_caption_timing;
  uint8_t caption_timing;
  KirinoCaptionBudget *budget;
  size_t max_input_bytes, max_retained_bytes, max_captions;
  size_t max_image_bytes, max_regions;
} KirinoCaptionConfig;

typedef struct {
  KirinoTrackID component;  /* Zero selects this handle's component. */
  KirinoCaptionPlane plane; /* UNKNOWN selects this handle's plane. */
  bool has_language_tag;
  uint8_t language_tag; /* Management tag 0..7, not ISO language. */
  uint64_t revision;
} KirinoCaptionSelection;

typedef struct {
  KirinoTime detection_time;
  KirinoObservationID observation;
  int64_t physical_offset; /* Update of free-mode time must name the original
                              packet. */
  const KirinoClockPublication *publication;
  KirinoClockStamp anchor; /* Borrowed native/observed clock proof. */
} KirinoCaptionFeedClock;

typedef struct {
  uint8_t tag;
  uint32_t language;
  bool supported;
} KirinoCaptionLanguageView;

typedef struct {
  KirinoSourceID source;
  KirinoObservationID observation;
  KirinoTrackID component;
  KirinoCaptionPlane plane;
  uint64_t epoch, selection_revision, document_serial;
  KirinoCaptionState state;
  uint8_t language_tag;
  uint32_t language;
  bool management_observed;
  uint64_t management_revision;
  const KirinoCaptionLanguageView *languages;
  size_t language_count;
  KirinoTime start, end;
  KirinoTime start_lower, start_upper;
  KirinoCaptionTimeBasis time_basis;
  const char *text;
  size_t text_size;
  bool text_complete;
} KirinoCaptionSnapshotView;

typedef struct {
  const char *const *families;
  size_t family_count;
} KirinoCaptionFontList;

typedef struct {
  uint32_t language;
  KirinoCaptionFontList fonts;
} KirinoCaptionLanguageFonts;

typedef struct {
  KirinoCaptionFontList common;
  const KirinoCaptionLanguageFonts *languages;
  size_t language_count;
} KirinoCaptionFonts;

typedef struct {
  int32_t max_width, max_height;
  size_t max_pixels, max_image_bytes, max_regions;
  KirinoCaptionFonts fonts; /* Copied; at most eight languages, 16 families/list,
               255 UTF-8 bytes/family. Empty restores defaults. */
} KirinoCaptionRenderConfig;

typedef struct {
  int32_t width, height;
  int32_t video_x, video_y, video_width, video_height; /* Zero rect uses whole canvas. */
  uint64_t render_revision, font_revision;
} KirinoCaptionRenderRequest;

typedef struct {
  int32_t x, y, width, height;
  size_t stride, size;
  const uint8_t *rgba; /* premultiplied RGBA8888, top row first */
} KirinoCaptionRegionView;

typedef struct {
  uint64_t epoch;
  uint64_t document_serial, selection_revision, render_revision, font_revision;
  KirinoTime start, end; /* end.valid=false for an indefinite interval */
  int32_t width, height;
  uint32_t language; /* ISO 639-2, packed as three bytes; zero unknown */
  size_t missing_font_families, missing_font_glyphs;
  const KirinoCaptionRegionView *regions;
  size_t region_count;
} KirinoCaptionImageView;

KirinoStatus kirino_caption_create(const KirinoCaptionConfig *, KirinoCaption **);
KirinoStatus kirino_caption_budget_create(const KirinoCaptionBudgetConfig *,
                                          KirinoCaptionBudget **);
void kirino_caption_budget_retain(KirinoCaptionBudget *);
void kirino_caption_budget_release(KirinoCaptionBudget *);
KirinoCaptionUsage kirino_caption_budget_usage(const KirinoCaptionBudget *);
/* One owned observer. Callbacks run outside the budget lock, must not block,
 * and only announce released capacity. A null observer removes it. */
KirinoStatus kirino_caption_budget_set_observer(KirinoCaptionBudget *,
                                                const KirinoCaptionBudgetObserver *);
KirinoStatus kirino_caption_feed_at(KirinoCaption *, const KirinoPacket *,
                                    const KirinoCaptionFeedClock *);
KirinoStatus kirino_caption_update_clock(KirinoCaption *, const KirinoCaptionFeedClock *);
/* Scheduler selection advances all languages and may evict earlier documents.
 * Raster uses retained snapshots. The player exposes no producer/history
 * handle. */
KirinoStatus kirino_caption_select(KirinoCaption *, const KirinoCaptionSelection *, KirinoTime,
                                   KirinoCaptionSnapshot **);
const KirinoCaptionSnapshotView *kirino_caption_snapshot_view(const KirinoCaptionSnapshot *);
void kirino_caption_snapshot_retain(KirinoCaptionSnapshot *);
void kirino_caption_snapshot_release(KirinoCaptionSnapshot *);
KirinoStatus kirino_caption_renderer_create(const KirinoCaptionRenderConfig *,
                                            KirinoCaptionRenderer **);
/* Serialize each renderer independently. Rendering never advances a producer.
 */
void kirino_caption_renderer_destroy(KirinoCaptionRenderer *);
KirinoStatus kirino_caption_renderer_set_fonts(KirinoCaptionRenderer *, const KirinoCaptionFonts *);
KirinoStatus kirino_caption_snapshot_render(KirinoCaptionRenderer *, const KirinoCaptionSnapshot *,
                                            const KirinoCaptionRenderRequest *,
                                            KirinoCaptionImage **);
void kirino_caption_reset(KirinoCaption *, uint64_t epoch);
void kirino_caption_destroy(KirinoCaption *);
const KirinoCaptionImageView *kirino_caption_image_view(const KirinoCaptionImage *);
void kirino_caption_image_retain(KirinoCaptionImage *);
void kirino_caption_image_release(KirinoCaptionImage *);
#ifdef __cplusplus
}
#endif
#endif
