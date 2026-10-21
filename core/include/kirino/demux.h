/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DEMUX_H
#define KIRINO_DEMUX_H
#include "kirino/analysis.h"
#include "kirino/broadcast.h"
#include "kirino/catalog.h"
#include "kirino/source.h"
#include "kirino/timing.h"
#ifdef __cplusplus
extern "C" {
#endif
/* A selected A/V decode timestamp regression greater than one second starts a
 * new epoch. Small reorder, forward gaps and MPEG-TS wrap keep source timing.
 * Consumers reset decoder/presentation state before accepting that new epoch.
 */
typedef struct KirinoDemux KirinoDemux;

typedef enum { KIRINO_INSPECTION_PLAYBACK, KIRINO_INSPECTION_HEADERS_ONLY } KirinoInspectionMode;

typedef enum {
  KIRINO_DEMUX_INPUT_SUPPORTED,
  KIRINO_DEMUX_INPUT_UNOBSERVED,
  KIRINO_DEMUX_INPUT_UNRECOGNIZED,
  KIRINO_DEMUX_TRANSPORT_UNSUPPORTED,
  KIRINO_DEMUX_INNER_UNSUPPORTED
} KirinoDemuxInputSupport;

/* Zero values choose bounded defaults. service_id=0 selects the first playable
 * program in PAT order; broadcast service IDs are nonzero. */
typedef struct {
  uint16_t service_id;
  uint64_t max_prepare_bytes, max_recovery_bytes;
  uint32_t max_prepare_milliseconds, max_recovery_milliseconds;
  KirinoInput *input;       /* Optional classified input; retained. */
  KirinoAnalysis *observer; /* Optional continuous observer; retained.
     It must belong to the same source identity as input. Its optional SI
     budgets and finish state do not limit playback program acquisition. */
  KirinoInspectionMode inspection;
} KirinoDemuxConfig;

/* Single worker per handle; only cancel may run concurrently. Open retains the
 * source until destroy (or failure). During open, call source.cancel directly.
 * Cancellation or a resource limit is terminal: destroy, never reuse. Output
 * handles are owned by the caller; immutable views last until final release. */
KirinoStatus kirino_demux_open(const KirinoSource *, const KirinoDemuxConfig *, KirinoDemux **);
/* Also returns bounded classification evidence when open is unsupported or
 * incomplete. The report owns no pointers and remains readable on failure. */
KirinoStatus kirino_demux_open_with_input_info(const KirinoSource *, const KirinoDemuxConfig *,
                                               KirinoDemux **, KirinoInputInfo *);
KirinoStatus kirino_demux_next(KirinoDemux *, KirinoPacket **);
KirinoClockStamp kirino_packet_clock_stamp(const KirinoPacket *);
KirinoStatus kirino_demux_clock_snapshot(KirinoDemux *, KirinoClockSnapshot **);
KirinoStatus kirino_demux_clock_publication(KirinoDemux *, KirinoClockPublication **);
/* Fixed-size query: no I/O, parse or allocation. */
KirinoStatus kirino_demux_time_info(const KirinoDemux *, KirinoRecordingTimeInfo *);
/* Probe through a separate validated reader, preserving playback input/epoch.
 * An optional observer must have this source identity and a different handle.
 */
KirinoStatus kirino_demux_probe_time_info(KirinoDemux *, const KirinoSource *,
                                          const KirinoRecordingProbeConfig *);
KirinoStatus kirino_demux_seek(KirinoDemux *, KirinoTime, KirinoTime *);
KirinoStatus kirino_demux_catalog(KirinoDemux *, KirinoCatalog **);
KirinoStatus kirino_demux_media_catalog(KirinoDemux *, KirinoMediaCatalog **);
KirinoDemuxInputSupport kirino_demux_input_support(const KirinoInputInfo *);
void kirino_demux_input_info(const KirinoDemux *, KirinoInputInfo *);
KirinoStatus kirino_demux_query_analysis(const KirinoDemux *, KirinoAcquisitionSummary *);
KirinoStatus kirino_demux_set_broadcast(KirinoDemux *, KirinoBroadcast *,
                                        const KirinoBroadcastRequest *);
KirinoStatus kirino_demux_analysis_snapshot(KirinoDemux *, uint32_t flags, KirinoSISnapshot **);
/* Compare selected-service track membership, kind, codec, time base and epoch
 * with an owned snapshot, without allocating. Codec payload/format changes are
 * handled by the decoder. Call on the same worker after next. NULL is changed.
 */
bool kirino_demux_catalog_changed(const KirinoDemux *, const KirinoCatalog *);
/* Same worker, including a source read callback. User-controlled output waits
 * suspend the active deadline and preserve its remaining budget. */
void kirino_demux_suspend_read_deadline(KirinoDemux *, bool);
void kirino_demux_cancel(KirinoDemux *);
void kirino_demux_destroy(KirinoDemux *);
#ifdef __cplusplus
}
#endif
#endif
