/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DEMUX_H
#define KIRINO_DEMUX_H
#include "kirino/analysis.h"
#include "kirino/broadcast.h"
#include "kirino/catalog.h"
#include "kirino/dvr.h"
#include "kirino/resume.h"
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
/* Serialized with next. range_input must have the same identity owner and an
 * independent source context, cursor and cancel path. It must already be probed.
 * Never opens a connection. Cancel range_input to interrupt only this operation.
 * Refusal preserves the primary input and any previously certified proof. */
KirinoStatus kirino_demux_prepare_resume(KirinoDemux *, KirinoInput *range_input,
                                         const KirinoResumeRequest *, KirinoResumeProof **,
                                         KirinoResumeReport *);
KirinoStatus kirino_demux_transport_capabilities(const KirinoDemux *,
                                                 KirinoTransportCapabilities *);

typedef enum { KIRINO_INSPECTION_PLAYBACK, KIRINO_INSPECTION_HEADERS_ONLY } KirinoInspectionMode;

typedef enum {
  KIRINO_DEMUX_INPUT_SUPPORTED,
  KIRINO_DEMUX_INPUT_UNOBSERVED,
  KIRINO_DEMUX_INPUT_UNRECOGNIZED,
  KIRINO_DEMUX_TRANSPORT_UNSUPPORTED,
  KIRINO_DEMUX_INNER_UNSUPPORTED
} KirinoDemuxInputSupport;

/* Zero values choose bounded defaults and automatic service selection. */
typedef struct {
  uint64_t max_prepare_bytes, max_recovery_bytes;
  uint32_t max_prepare_milliseconds, max_recovery_milliseconds;
  KirinoAnalysis *observer; /* Optional continuous observer; retained.
     It must belong to the same source identity as input. Its optional SI
     budgets and finish state do not limit playback program acquisition. */
  KirinoInspectionMode inspection;
  /* Obtained from an admitted positioned reader of this source/service.
   * Copied during open. The caller supplies the admitted timeline scope. */
  const KirinoDVRClockBinding *dvr_clock;
  const KirinoRecordingOrigin *recording_origin; /* Seed internal analysis before feed. */
  /* Synchronous compressed-storage admission, including preparation and new
   * streams. projected_bytes includes conservative parser peak storage and
   * packet/configuration ownership for this kind. MMT invokes it before sample
   * copy; bounded upstream reassembly has a separate parser budget.
   * Return OK to admit; any refusal becomes LIMIT.
   * The callback may release caller-owned packets but must not reenter demux,
   * read/seek the source, or retain the callback arguments. Context is borrowed
   * through destroy, including failed open. */
  void *buffer_admission_context;
  KirinoStatus (*buffer_admission)(void *, KirinoMediaKind, uint64_t projected_bytes);
  KirinoServiceSelector selection;
  /* MMT only: continue the media timeline of an earlier demux of the same
   * source, as kirino_demux_mmt_timeline_origin reported it. A demux opened
   * at a byte position then reports the times the earlier one would. */
  bool has_mmt_timeline_origin;
  int64_t mmt_timeline_origin_us;
  /* Playback only; count compressed payload once at successful public next. */
  bool observe_track_bitrates;
} KirinoDemuxConfig;

/* Single worker per handle; only cancel may run concurrently. Open retains the
 * source until destroy (or failure). During open, call source.cancel directly.
 * Cancellation or a resource limit is terminal: destroy, never reuse. Output
 * handles are owned by the caller; immutable views last until final release. */
KirinoStatus kirino_demux_open(const KirinoSource *, const KirinoDemuxConfig *, KirinoDemux **);

typedef struct {
  KirinoInputInfo input;
  KirinoServiceSelectionInfo selection;
} KirinoDemuxOpenInfo;

/* Also returns bounded classification evidence when open is unsupported or
 * incomplete. The report owns no pointers and remains readable on failure. */
KirinoStatus kirino_demux_open_with_info(const KirinoSource *, const KirinoDemuxConfig *,
                                         KirinoDemux **, KirinoDemuxOpenInfo *);
/* Opens the input's cursor, reusing any classified prefix. Keeps an independent
 * reference on success. Keep the caller's reference until open returns and use
 * kirino_input_cancel(input) to interrupt open from another thread.
 * The optional report follows the same contract as open_with_info. */
KirinoStatus kirino_demux_open_input(KirinoInput *, const KirinoDemuxConfig *, KirinoDemux **,
                                     KirinoDemuxOpenInfo *);
KirinoStatus kirino_demux_next(KirinoDemux *, KirinoPacket **);

enum { KIRINO_MAX_TRACK_BITRATES = 256 };

typedef struct {
  KirinoTrackID track;
  KirinoServiceID service;
  KirinoObservationID observation;
  uint64_t configuration_revision, epoch;
  int64_t begin_us, end_us;
  uint64_t payload_bytes;
  double bits_per_second;
} KirinoTrackBitrate;

/* Same worker as next; no I/O, decode or allocation. Returns written entries,
 * or available count for NULL output and zero capacity. Opt-in playback only.
 * Each estimate covers a completed [begin_us,end_us) media-time interval of at
 * least one second, using DTS then PTS; equal timestamps share one group.
 * Unknown/corrupt/backward timestamps and gaps over five seconds clear the
 * track estimate. Seek, removed tracks and changed run scopes clear old values.
 * At most KIRINO_MAX_TRACK_BITRATES tracks are observed. */
size_t kirino_demux_track_bitrates(const KirinoDemux *, KirinoTrackBitrate *, size_t capacity);
KirinoStatus kirino_demux_selection_info(const KirinoDemux *, KirinoServiceSelectionInfo *);

/* Immutable compressed-media incarnation. The view and codec bytes are borrowed
 * from the packet and survive seek and demux destruction until packet release.
 */
typedef struct {
  uint64_t run_id;
  KirinoTrackView track;
  uint64_t epoch;
  uint64_t observed_offset;
} KirinoDemuxRunView;

const KirinoDemuxRunView *kirino_packet_run(const KirinoPacket *);

typedef enum {
  KIRINO_RUN_END_PMT_CUTOFF,
  KIRINO_RUN_END_SOURCE_END,
  KIRINO_RUN_END_SEEK_INVALIDATION,
  KIRINO_RUN_END_LIMIT,
  KIRINO_RUN_END_AMBIGUOUS_REUSE,
  KIRINO_RUN_END_SUCCESSOR,    /* A new configuration or epoch of the track began. */
  KIRINO_RUN_END_TRACK_REMOVED /* Signalling removed the track and its pending media. */
} KirinoDemuxRunEndReason;

typedef struct {
  uint64_t run_id;
  KirinoTrackID identity;
  uint64_t epoch;
  KirinoDemuxRunEndReason reason;
  int64_t cutoff_offset; /* Consumed source position, -1 when unavailable. */
} KirinoDemuxRunEnd;

typedef struct {
  uint64_t configuration_bytes; /* Descriptor plus retained codec allocation. */
  uint64_t buffered_bytes, late_bytes_after_cutoff;
  int64_t consumed_offset;           /* FFmpeg consumed position; excludes AVIO read-ahead. */
  int64_t retirement_offset;         /* Consumed position at first retirement. */
  uint64_t acquisition_milliseconds; /* Active reads since retirement. */
  bool retired, sealing, input_closed;
} KirinoDemuxRunBufferInfo;

/* Only retired runs may be sealed. This explicitly cuts off future ingress;
 * it is a bounded policy decision, not proof that no old media exists later.
 * next delivers the retained PES/parser tail before poll_run_end reports
 * closure. All functions share the demux worker. No zero-payload media markers
 * are used. */
/* Fixed worker inventory, without I/O or allocation. Includes open bindings
 * and closed bindings still owned by compressed packets. A run_at view's codec
 * bytes are borrowed until the next inventory query or demux mutation.
 * MMT lists only the 256 most recently closed bindings; an older one stays
 * valid on the packets that own it, and seal_run and run_buffer_info still
 * report it as closed. MMT queues at most 4096 unpolled run ends and drops the
 * oldest beyond that, so a consumer must poll while it reads packets. */
size_t kirino_demux_run_count(KirinoDemux *);
KirinoStatus kirino_demux_run_at(KirinoDemux *, size_t index, KirinoDemuxRunView *);
/* Saturated cumulative discarded late payload, including closed bindings
 * whose packet/config owners have already been released. Seek resets it. */
KirinoStatus kirino_demux_retirement_late_bytes(KirinoDemux *, uint64_t *);
KirinoStatus kirino_demux_seal_run(KirinoDemux *, uint64_t run_id);
KirinoStatus kirino_demux_poll_run_end(KirinoDemux *, KirinoDemuxRunEnd *);
/* Payload and configuration ownership must be charged to the caller's shared
 * compressed-media budget. late_bytes_after_cutoff is a saturated diagnostic;
 * callers must inspect it while acquiring subsequent input. */
/* Sets the active run's share of the compressed budget, including its immutable
 * configuration. TS also requires space for its parser tail. An MMT run has no
 * parser tail, so this checks the retained configuration against the limit.
 * KIRINO_LIMIT means the requested budget is too small. */
KirinoStatus kirino_demux_set_run_buffer_limit(KirinoDemux *, uint64_t run_id, uint64_t max_bytes);
KirinoStatus kirino_demux_run_buffer_info(KirinoDemux *, uint64_t run_id,
                                          KirinoDemuxRunBufferInfo *);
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

typedef struct {
  uint64_t requested_offset, seek_offset;
  KirinoTime first_packet_time;
} KirinoByteSeekResult;

/* Full finite resource, physical bytes including TS wrappers. Bounded lookup
   may start before requested_offset; decoded playback chooses its own start. */
KirinoStatus kirino_demux_seek_byte(KirinoDemux *, uint64_t, KirinoByteSeekResult *);
/* The NTP-based origin of an MMT demux's media timeline, in microseconds.
   AGAIN until the first timed sample; UNSUPPORTED for other transports. */
KirinoStatus kirino_demux_mmt_timeline_origin(const KirinoDemux *, int64_t *);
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
