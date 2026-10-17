/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DEMUX_H
#define KIRINO_DEMUX_H
#include "kirino/source.h"
#ifdef __cplusplus
extern "C" {
#endif
/* A selected A/V decode timestamp regression greater than one second starts a
 * new epoch. Small reorder, forward gaps and MPEG-TS wrap keep source timing.
 * Consumers reset decoder/presentation state before accepting that new epoch.
 */
typedef struct KirinoDemux KirinoDemux;

/* Zero values choose bounded defaults. service_id=0 selects the first playable
 * program in PAT order; broadcast service IDs are nonzero. */
typedef struct {
  uint16_t service_id;
  uint64_t max_prepare_bytes, max_recovery_bytes;
  uint32_t max_prepare_milliseconds, max_recovery_milliseconds;
} KirinoDemuxConfig;

/* Single worker per handle; only cancel may run concurrently. Open retains the
 * source until destroy (or failure). During open, call source.cancel directly.
 * Cancellation or a resource limit is terminal: destroy, never reuse. Output
 * handles are owned by the caller; immutable views last until final release. */
KirinoStatus kirino_demux_open(const KirinoSource *, const KirinoDemuxConfig *, KirinoDemux **);
KirinoStatus kirino_demux_next(KirinoDemux *, KirinoPacket **);
KirinoStatus kirino_demux_seek(KirinoDemux *, KirinoTime, KirinoTime *);
KirinoStatus kirino_demux_catalog(KirinoDemux *, KirinoCatalog **);
/* Compare selected-service track membership, kind, codec, time base and epoch
 * with an owned snapshot, without allocating. Codec payload/format changes are
 * handled by the decoder. Call on the same worker after next. NULL is changed. */
bool kirino_demux_catalog_changed(const KirinoDemux *, const KirinoCatalog *);
void kirino_demux_cancel(KirinoDemux *);
void kirino_demux_destroy(KirinoDemux *);
#ifdef __cplusplus
}
#endif
#endif
