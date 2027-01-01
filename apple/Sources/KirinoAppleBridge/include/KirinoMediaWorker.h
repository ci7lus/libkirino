/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MEDIA_WORKER_H
#define KIRINO_MEDIA_WORKER_H
#include "KirinoCaptions.h"
#include "KirinoFrameBridge.h"
#include "KirinoInputBridge.h"
#include "kirino/commercial.h"
#include "kirino/mmt_application_presentation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoAppleWorker KirinoAppleWorker;
typedef struct KirinoAppleOpenInput KirinoAppleOpenInput;
typedef struct KirinoAppleMedia KirinoAppleMedia;

typedef enum {
  KIRINO_APPLE_START_NORMAL,
  KIRINO_APPLE_START_RECORDING_SEEK,
  KIRINO_APPLE_START_POSITIONED_DVR
} KirinoAppleStartMode;

typedef enum {
  KIRINO_APPLE_SEEK_NONE,
  KIRINO_APPLE_SEEK_MEDIA_TIME,
  KIRINO_APPLE_SEEK_PHYSICAL_BYTE
} KirinoAppleSeekKind;

/* MEDIA_TIME uses media_time. PHYSICAL_BYTE starts at physical_byte; a valid
 * media_time then also drops output before that time, so a byte position
 * estimated before a time lands on it. trim_read_bytes widens the pre-roll
 * read bound by the span between the two. */
typedef struct {
  KirinoAppleSeekKind kind;
  KirinoTime media_time;
  uint64_t physical_byte;
  uint64_t trim_read_bytes;
} KirinoAppleSeekTarget;

typedef enum {
  KIRINO_APPLE_SEEK_PENDING,
  KIRINO_APPLE_SEEK_SAMPLE,
  KIRINO_APPLE_SEEK_END
} KirinoAppleSeekStartKind;

typedef struct {
  KirinoAppleSeekStartKind kind;
  KirinoTime pts, duration;
  KirinoSourcePosition source_position;
  uint64_t track_revision;
} KirinoAppleSeekStart;

typedef enum {
  KIRINO_APPLE_DEINTERLACE_YADIF,
  KIRINO_APPLE_DEINTERLACE_BWDIF
} KirinoAppleDeinterlaceAlgorithm;

typedef enum {
  KIRINO_APPLE_DEINTERLACE_PER_FIELD,
  KIRINO_APPLE_DEINTERLACE_PER_FRAME
} KirinoAppleDeinterlaceOutput;

/* Zero is YADIF with one output per field. Progressive video is never
 * deinterlaced. */
typedef struct {
  KirinoAppleDeinterlaceAlgorithm algorithm;
  KirinoAppleDeinterlaceOutput output;
  /* Recover 24000/1001 film only on a stable 3:2 cadence. Off by default. */
  bool inverse_telecine;
} KirinoAppleDeinterlace;

typedef struct {
  KirinoDemuxConfig demux;
  KirinoDecodeConfig decode;
  /* Optional independent validated reader, borrowed only during open. */
  const KirinoSource *time_probe_source;
  KirinoRecordingProbeConfig time_probe;
  KirinoDemuxOpenInfo *open_result; /* Borrowed output only during open, including failure. */
  KirinoAppleFailureDetail *failure_result; /* Borrowed output during open. */
  uint64_t worker_generation;
  KirinoAppleStartMode start_mode;
  bool initialize_at_byte_seek;
  void *initialization_context;
  void (*initialization_complete)(void *);
  KirinoAppleSeekTarget seek_target;
  uint32_t seek_preroll_milliseconds;
  /* Zero uses the demux recovery allowance for position lookup. */
  uint32_t seek_lookup_milliseconds;
  /* Packet reads while waiting for seek output. Zero keeps the recovery allowance. */
  uint32_t seek_read_milliseconds;
  size_t max_kd_frames, max_kd_bytes;
  /* Fixed for the worker. Unknown values fail open with INVALID_DATA. */
  KirinoAppleDeinterlace deinterlace;
  size_t max_video_packet_bytes, max_audio_packet_bytes, max_packet_count;
  /* Compressed video sent after INVALID_DATA before a frame must come out.
   * Zero selects 32 MiB. Audio uses demux.max_recovery_bytes. */
  uint64_t max_video_recovery_bytes;
  KirinoCaptionBudget *caption_budget; /* Borrowed at open; worker retains. */
  KirinoVideoBudget *video_budget; /* Borrowed at open; one scope retained across worker output. */
  /* Borrowed; must outlive the worker. Fed the decoded audio of an MPEG-2 TS
   * source. An MMT source never feeds it. */
  KirinoCommercialDetector *commercial_detector;
} KirinoAppleWorkerConfig;

typedef struct {
  KirinoInputInfo input;
  uint64_t input_bytes;
  uint32_t remaining_prepare_milliseconds;
} KirinoAppleOpenInputInfo;

/* The most bytes classification reads before it gives up. An input that keeps
 * the prefix for replay must hold this much. */
size_t kirino_apple_input_probe_bytes(void);
/* Classification owns one positioned reader and creates no analysis or decoder.
 * The request must not supply observer or time_probe_source. Completion
 * context is borrowed until initialization finishes or this owner is destroyed.
 * All other retained request values survive the caller's configuration storage.
 */
KirinoStatus kirino_apple_open_input(const KirinoSource *, KirinoSourceIdentity *,
                                     const KirinoAppleWorkerConfig *, KirinoAppleOpenInput **,
                                     KirinoDemuxOpenInfo *);
void kirino_apple_open_input_info(const KirinoAppleOpenInput *, KirinoAppleOpenInputInfo *);
void kirino_apple_open_input_destroy(KirinoAppleOpenInput *);
/* Consumes and clears the input slot on success or failure. Observer and
 * optional timing callbacks are borrowed for this call; demux retains observer.
 */
KirinoStatus kirino_apple_worker_open_prepared(KirinoAppleOpenInput **, KirinoAnalysis *,
                                               const KirinoSource *,
                                               const KirinoRecordingProbeConfig *,
                                               KirinoAppleWorker **, KirinoDemuxOpenInfo *,
                                               KirinoAppleFailureDetail *);

/* How a decoded picture became an output picture. NONE is not video or not
 * observed. Film restored from 3:2 pulldown is INVERSE_TELECINE. */
typedef enum {
  KIRINO_APPLE_VIDEO_PROCESSING_NONE,
  KIRINO_APPLE_VIDEO_PROCESSING_PROGRESSIVE,
  KIRINO_APPLE_VIDEO_PROCESSING_DEINTERLACED,
  KIRINO_APPLE_VIDEO_PROCESSING_INVERSE_TELECINE
} KirinoAppleVideoProcessing;

typedef struct {
  KirinoMediaKind kind;
  KirinoTrackID track_id;
  int32_t ts_pid;
  uint64_t epoch, format_id, audio_revision, video_revision;
  size_t byte_count;
  /* Worker-scoped video identity, stable through offer retries. Audio is zero.
   * Output index is 0 for a picture that was not deinterlaced, otherwise its
   * 1-based output within the decoded frame: 1 and 2 per field, 1 per frame.
   * A restored film picture has index 0 and identifies the first input used. */
  uint64_t video_sample_serial, video_frame_serial;
  uint8_t video_output_index;
  KirinoSourcePosition source_position;
  bool video_software_decoded;
  KirinoAppleVideoProcessing video_processing;
} KirinoAppleMediaView;

/* All calls on one dedicated worker. Cancellation uses the retained source.
 * step publishes stable converted offers; receive transfers only that offer.
 */
KirinoMediaCatalog *kirino_apple_worker_media_catalog(const KirinoAppleWorker *);
uint64_t kirino_apple_worker_media_catalog_revision(const KirinoAppleWorker *);
void kirino_apple_worker_time_info(const KirinoAppleWorker *, KirinoRecordingTimeInfo *);

typedef struct {
  KirinoServiceID service;
  KirinoObservationID observation;
  uint64_t epoch, catalog_revision, audio_revision, video_revision;
  KirinoDecodedTrackFormat audio, video;
  /* The last output picture of the current video decoder, ahead of display. */
  KirinoAppleVideoProcessing video_processing;
} KirinoApplePlaybackStatistics;

/* Reads the current worker-owned decoders and demux on the worker thread.
 * Returns the number of bitrate entries written. */
size_t kirino_apple_worker_playback_statistics(KirinoAppleWorker *, KirinoApplePlaybackStatistics *,
                                               KirinoTrackBitrate *, size_t);
/* Same dedicated worker as step; these never start media decoding. */
void kirino_apple_worker_input_info(const KirinoAppleWorker *, KirinoInputInfo *);
KirinoStatus kirino_apple_worker_query_analysis(const KirinoAppleWorker *,
                                                KirinoAcquisitionSummary *);
KirinoStatus kirino_apple_worker_set_broadcast(KirinoAppleWorker *, KirinoBroadcast *,
                                               const KirinoBroadcastRequest *);
KirinoStatus kirino_apple_worker_analysis_snapshot(KirinoAppleWorker *, uint32_t flags,
                                                   KirinoSISnapshot **);
/* Transfers a reference, independent of the worker lifetime. */
KirinoStatus kirino_apple_worker_clock_snapshot(KirinoAppleWorker *, KirinoClockSnapshot **);
size_t kirino_apple_worker_caption_count(const KirinoAppleWorker *);
/* Changes whenever the worker replaces its caption stores, including on a
 * native epoch change without a catalog change. */
uint64_t kirino_apple_worker_caption_revision(const KirinoAppleWorker *);
KirinoAppleCaptions *kirino_apple_worker_caption_at(const KirinoAppleWorker *, size_t);

typedef struct {
  bool audio, video;
  KirinoTime position;
} KirinoAppleDemand;

typedef struct {
  bool available;
  uint64_t sequence;
  KirinoAppleMediaView media;
  KirinoTime pts, duration;
} KirinoAppleMediaOffer;

typedef struct {
  uint64_t revision;
  KirinoObservationID observation;
  uint64_t epoch;
  uint16_t service_id;
  KirinoTrackID track;
  uint64_t media_revision;
  bool available;
  uint64_t byte_delta, interval_us;
  KirinoTime anchor_pts;
  int64_t anchor_offset;
} KirinoAppleSeekRateInfo;

typedef struct {
  uint64_t epoch;
  KirinoAppleSeekRateInfo seek_rate;
  KirinoAppleFailureDetail failure;
  KirinoAppleMediaOffer audio, video;
  bool audio_drained, video_drained;
  bool did_work;
  uint64_t input_bytes, video_overflows;
  uint64_t produced_audio_buffers, produced_video_frames, discarded_video_offers;
  uint64_t invalid_data, video_recovery_limits;
  KirinoTime epoch_start;
  KirinoAppleSeekStart seek_start;
  bool pending_video_input;
  size_t kd_intervals;
  size_t audio_packet_bytes, video_packet_bytes;
  size_t peak_audio_packet_bytes, peak_video_packet_bytes;
  size_t audio_packet_count, video_packet_count;
  size_t peak_audio_packet_count, peak_video_packet_count;
} KirinoAppleStepView;

KirinoStatus kirino_apple_worker_step(KirinoAppleWorker *, const KirinoAppleDemand *,
                                      KirinoAppleStepView *);
/* Called from the step's input read while the source has no data: decodes packets the
   worker already holds, without reading input. KIRINO_AGAIN when nothing progressed;
   KIRINO_UNSUPPORTED when the worker is not waiting for input, so its offers must not be
   received. */
KirinoStatus kirino_apple_worker_service(KirinoAppleWorker *, const KirinoAppleDemand *,
                                         KirinoAppleStepView *);
KirinoStatus kirino_apple_worker_receive(KirinoAppleWorker *, KirinoMediaKind, uint64_t sequence,
                                         KirinoAppleMedia **);

typedef enum {
  KIRINO_SELECT_AUTOMATIC,
  KIRINO_SELECT_SPECIFIED,
  KIRINO_SELECT_DISABLED,
  KIRINO_SELECT_UNAVAILABLE
} KirinoTrackSelectionMode;

typedef enum {
  KIRINO_SELECTION_AVAILABLE,
  KIRINO_SELECTION_UNAVAILABLE,
  KIRINO_SELECTION_DISABLED,
  KIRINO_SELECTION_PENDING
} KirinoSelectionState;

typedef enum {
  KIRINO_SELECTION_NO_REASON,
  KIRINO_SELECTION_TRACK_MISSING,
  KIRINO_SELECTION_UNSUPPORTED,
  KIRINO_SELECTION_MISSING_IDENTITY,
  KIRINO_SELECTION_AMBIGUOUS_IDENTITY,
  KIRINO_SELECTION_SERVICE_CHANGED,
  KIRINO_SELECTION_ALIGNMENT_LIMIT,
  KIRINO_SELECTION_DECODER_CONFIGURATION,
  KIRINO_SELECTION_DECODER_FAILURE
} KirinoSelectionReason;

typedef struct {
  KirinoTrackSelectionMode mode;
  KirinoSourceID source;
  KirinoTrackID track;
  KirinoAACSelection dual_mono;
  uint64_t revision;
  KirinoTime position;
  KirinoSelectionReason unavailable_reason;
  /* Changing it reselects the track like dual_mono; DIRECT is the default. */
  KirinoAppleAudioOutput output;
} KirinoAudioSelectionCommand;

typedef struct {
  KirinoTrackSelectionMode mode;
  KirinoSourceID source;
  KirinoTrackID track;
  uint64_t revision;
  KirinoTime position;
  KirinoSelectionReason unavailable_reason;
} KirinoVideoSelectionCommand;

typedef struct {
  KirinoSourceID source;
  uint64_t requested_revision, applied_revision, media_revision;
  KirinoTrackID applied_track;
  KirinoSelectionState state;
  KirinoSelectionReason reason;
  /* Valid for DECODER_CONFIGURATION or DECODER_FAILURE. */
  KirinoStatus decoder_status;
  KirinoDecodeFailure decoder_failure;
} KirinoSelectionResult;

/* Selection is also safe in a source read callback on this same worker. The
 * callback must resume its read without exposing a temporary error to demux. */
KirinoStatus kirino_apple_worker_select_audio(KirinoAppleWorker *,
                                              const KirinoAudioSelectionCommand *,
                                              KirinoSelectionResult *);
void kirino_apple_worker_audio_selection(const KirinoAppleWorker *, KirinoSelectionResult *);
KirinoStatus kirino_apple_worker_select_video(KirinoAppleWorker *,
                                              const KirinoVideoSelectionCommand *,
                                              KirinoSelectionResult *);
void kirino_apple_worker_video_selection(const KirinoAppleWorker *, KirinoSelectionResult *);
bool kirino_apple_worker_waiting_for_selection(const KirinoAppleWorker *);
void kirino_apple_worker_suspend_read_deadline(KirinoAppleWorker *, bool);
void kirino_apple_worker_destroy(KirinoAppleWorker *);
const KirinoAppleMediaView *kirino_apple_media_view(const KirinoAppleMedia *);
CMSampleBufferRef kirino_apple_media_sample(const KirinoAppleMedia *) CF_RETURNS_NOT_RETAINED;
void kirino_apple_media_release(KirinoAppleMedia *);
void kirino_apple_media_retain(KirinoAppleMedia *);
/* The media owner proves the native sample extent. presented uses its native
 * epoch; presentation_epoch belongs to the actual output receipt. No decoder
 * or worker lifetime is required. Missing provenance yields an unknown result.
 */
KirinoStatus kirino_apple_media_program_projection(
    const KirinoAppleMedia *, const KirinoSISnapshot *, const KirinoClockSnapshot *,
    KirinoServiceID, uint64_t presentation_epoch, KirinoTime presented, KirinoProgramProjection **);
/* The MMT media timeline origin; see kirino_demux_mmt_timeline_origin. */
KirinoStatus kirino_apple_worker_mmt_timeline_origin(KirinoAppleWorker *, int64_t *);
KirinoStatus kirino_apple_worker_clock_publication(KirinoAppleWorker *, KirinoClockPublication **);
typedef struct KirinoOwnedClockProof KirinoOwnedClockProof;
KirinoStatus kirino_apple_media_detach_clock_proof(const KirinoAppleMedia *,
                                                   KirinoOwnedClockProof **);

typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  uint64_t source_offset, stc_90khz, interval_first_pcr_offset;
  KirinoTime recording_position, utc_lower, utc_upper;
  KirinoRecordingOriginView recording_start;
  KirinoTime program_start_utc;
  bool valid, recording_origin_proven;
} KirinoBroadcastPresentedClock;

KirinoStatus kirino_owned_clock_proof_broadcast(const KirinoOwnedClockProof *,
                                                const KirinoSISnapshot *,
                                                const KirinoClockPublication *, KirinoServiceID,
                                                KirinoTrackID, uint64_t native_epoch,
                                                uint64_t presentation_epoch, KirinoTime,
                                                KirinoBroadcastPresentedClock *);
/* Exact original PES provenance; reception/revision are filled by the owner. */
KirinoStatus kirino_owned_clock_proof_source_position(const KirinoOwnedClockProof *,
                                                      KirinoDVRSourcePosition *);
void kirino_owned_clock_proof_release(KirinoOwnedClockProof *);
KirinoStatus kirino_owned_clock_proof_project(const KirinoOwnedClockProof *,
                                              const KirinoSISnapshot *,
                                              const KirinoClockPublication *, KirinoServiceID,
                                              KirinoTrackID, uint64_t native_epoch,
                                              uint64_t presentation_epoch, KirinoTime,
                                              KirinoProgramProjection **);
KirinoStatus kirino_owned_clock_proof_mmt_application(
    const KirinoOwnedClockProof *, const KirinoMMTApplicationSnapshot *,
    const KirinoClockPublication *, KirinoServiceID, KirinoTrackID, uint64_t native_epoch,
    uint64_t presentation_epoch, KirinoTime, KirinoMMTApplicationProjection **);
#ifdef __cplusplus
}
#endif
#endif
