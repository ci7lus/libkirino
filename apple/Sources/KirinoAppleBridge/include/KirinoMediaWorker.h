/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MEDIA_WORKER_H
#define KIRINO_MEDIA_WORKER_H
#include "KirinoCaptions.h"
#include "KirinoFrameBridge.h"
#include "KirinoInputBridge.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoAppleWorker KirinoAppleWorker;
typedef struct KirinoAppleMedia KirinoAppleMedia;

typedef struct {
  KirinoDemuxConfig demux;
  KirinoDecodeConfig decode;
  uint64_t worker_generation;
  bool seek_enabled;
  KirinoTime seek;
  uint32_t seek_preroll_milliseconds;
  size_t max_kd_frames, max_kd_bytes;
} KirinoAppleWorkerConfig;

typedef struct {
  KirinoMediaKind kind;
  KirinoTrackID track_id;
  int32_t ts_pid;
  uint64_t epoch, format_id;
  size_t byte_count;
} KirinoAppleMediaView;

/* All calls on one dedicated worker. Cancellation uses the retained source.
 * next transfers one owned media, or returns a distinct terminal/recovery code.
 */
KirinoStatus kirino_apple_worker_open(const KirinoSource *, const KirinoAppleWorkerConfig *,
                                      KirinoAppleWorker **);
KirinoMediaCatalog *kirino_apple_worker_media_catalog(const KirinoAppleWorker *);
uint64_t kirino_apple_worker_media_catalog_revision(const KirinoAppleWorker *);
/* Same dedicated worker as next; these never start media decoding. */
void kirino_apple_worker_input_info(const KirinoAppleWorker *, KirinoInputInfo *);
KirinoStatus kirino_apple_worker_query_analysis(const KirinoAppleWorker *,
                                                KirinoAcquisitionSummary *);
KirinoStatus kirino_apple_worker_analysis_snapshot(KirinoAppleWorker *, uint32_t flags,
                                                   KirinoSISnapshot **);
/* Transfers a reference, independent of the worker lifetime. */
KirinoAppleCaptions *kirino_apple_worker_captions(const KirinoAppleWorker *);
KirinoStatus kirino_apple_worker_next(KirinoAppleWorker *, KirinoAppleMedia **);
KirinoStatus kirino_apple_worker_select_audio(KirinoAppleWorker *, KirinoTrackID track_id,
                                              KirinoAACSelection);
void kirino_apple_worker_destroy(KirinoAppleWorker *);
const KirinoAppleMediaView *kirino_apple_media_view(const KirinoAppleMedia *);
CMSampleBufferRef kirino_apple_media_sample(const KirinoAppleMedia *) CF_RETURNS_NOT_RETAINED;
void kirino_apple_media_release(KirinoAppleMedia *);
#ifdef __cplusplus
}
#endif
#endif
