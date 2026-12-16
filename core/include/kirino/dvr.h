/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_DVR_H
#define KIRINO_DVR_H
#include "kirino/input.h"
#include "kirino/source.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoDVR KirinoDVR;
typedef struct KirinoRemoteCache KirinoRemoteCache;
typedef struct KirinoDVRBytes KirinoDVRBytes;
typedef struct KirinoDVRSnapshot KirinoDVRSnapshot;
typedef struct KirinoDVRReader KirinoDVRReader;
typedef struct KirinoAnalysis KirinoAnalysis;
typedef struct KirinoRecordingOrigin KirinoRecordingOrigin;
typedef struct KirinoTSWriteJob KirinoTSWriteJob;
typedef struct KirinoTSWriteResult KirinoTSWriteResult;

typedef enum {
  KIRINO_DVR_AVAILABLE,
  KIRINO_DVR_PENDING,
  KIRINO_DVR_DISABLED,
  KIRINO_DVR_NOT_SEEKABLE,
  KIRINO_DVR_INSUFFICIENT_BOOTSTRAP,
  KIRINO_DVR_POSITION_EVICTED,
  KIRINO_DVR_READER_OVERRUN,
  KIRINO_DVR_STALE_IDENTITY,
  KIRINO_DVR_TIMELINE_BOUNDARY,
  KIRINO_DVR_UNSUPPORTED_INPUT,
  KIRINO_DVR_LIMIT,
  KIRINO_DVR_FUTURE_LIMIT,
  KIRINO_DVR_POSITION_UNAVAILABLE,
  KIRINO_DVR_CANCELLED,
  KIRINO_DVR_INPUT_ENDED,
  KIRINO_DVR_INPUT_FAILED,
  KIRINO_DVR_HISTORY_FAILED
} KirinoDVRReason;

typedef enum {
  KIRINO_DVR_RESOURCE_NONE,
  KIRINO_DVR_RESOURCE_TOTAL,
  KIRINO_DVR_RESOURCE_SNAPSHOT,
  KIRINO_DVR_RESOURCE_INDEX,
  KIRINO_DVR_RESOURCE_READER_COUNT,
  KIRINO_DVR_RESOURCE_READER_BYTES,
  KIRINO_DVR_RESOURCE_JOB_COUNT,
  KIRINO_DVR_RESOURCE_EXPORT_PIN,
  KIRINO_DVR_RESOURCE_WRITER_QUEUE,
  KIRINO_DVR_RESOURCE_INPUT_TOTAL,
  KIRINO_DVR_RESOURCE_CAPTURE_QUEUE,
  KIRINO_DVR_RESOURCE_SYSTEM_ALLOCATION,
  KIRINO_DVR_RESOURCE_HISTORY
} KirinoDVRResourceKind;

typedef enum { KIRINO_DVR_UNIT_BYTES, KIRINO_DVR_UNIT_COUNT } KirinoDVRResourceUnit;

typedef struct {
  KirinoDVRResourceKind kind;
  KirinoDVRResourceUnit unit;
  uint64_t requested, used, limit;
} KirinoDVRResourceFailure;

typedef enum {
  KIRINO_DVR_STAGE_NONE,
  KIRINO_DVR_STAGE_CREATE,
  KIRINO_DVR_STAGE_SNAPSHOT,
  KIRINO_DVR_STAGE_RESOLVE,
  KIRINO_DVR_STAGE_BIND,
  KIRINO_DVR_STAGE_FEED,
  KIRINO_DVR_STAGE_HISTORY_PACKET,
  KIRINO_DVR_STAGE_HISTORY_GAP,
  KIRINO_DVR_STAGE_READER,
  KIRINO_DVR_STAGE_RECORD,
  KIRINO_DVR_STAGE_EXPORT,
  KIRINO_DVR_STAGE_RESERVE,
  KIRINO_DVR_STAGE_FINISH,
  KIRINO_DVR_STAGE_CLEAR,
  KIRINO_DVR_STAGE_RETURN,
  KIRINO_DVR_STAGE_POSITION,
  KIRINO_DVR_STAGE_WRITE,
  KIRINO_DVR_STAGE_CACHE,
  KIRINO_DVR_STAGE_ENTRY_PREPARE,
  KIRINO_DVR_STAGE_ENTRY_COMMIT,
  KIRINO_DVR_STAGE_RESTART
} KirinoDVRFailureStage;

typedef struct {
  KirinoDVRFailureStage stage;
  KirinoStatus native_status;
  bool has_reason, has_resource;
  KirinoDVRReason reason;
  KirinoDVRResourceFailure resource;
} KirinoDVRFailureDetail;

typedef enum {
  KIRINO_DVR_HISTORY_NONE,
  KIRINO_DVR_HISTORY_FUTURE_LIMIT,
  KIRINO_DVR_HISTORY_FAILURE,
  KIRINO_DVR_HISTORY_CAPACITY_LIMIT
} KirinoDVRHistoryEndKind;

typedef struct {
  KirinoDVRHistoryEndKind kind;
  uint64_t dvr_id, reception_id, connection_revision, event_revision, offset;
  KirinoDVRFailureDetail detail;
} KirinoDVRHistoryEnd;

/* Derive max_index_entries from max_index_bytes. An explicit zero stays invalid. */
#define KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES UINT64_MAX

typedef struct {
  uint64_t max_total_bytes, max_past_bytes, max_future_bytes;
  uint64_t max_index_bytes, max_index_entries, max_bootstrap_bytes;
  uint64_t max_readers, max_reader_bytes, max_jobs, max_export_pin_bytes;
  uint64_t max_writer_queue_bytes, max_snapshot_bytes;
} KirinoDVRLimits;

/* 履歴容量と総上限の事前検証。索引などの条件は作成時に検査し、資源の確保・予約は行わない。 */
KirinoStatus kirino_dvr_validate_limits(const KirinoDVRLimits *, KirinoDVRFailureDetail *);

/* TS/MMT共通の推奨総量。max_total_bytesだけを無視し、失敗時は*outを0にする。 */
KirinoStatus kirino_dvr_recommended_total_bytes(const KirinoDVRLimits *, uint64_t *out,
                                                KirinoDVRFailureDetail *);

/* History retains either normalized TS packets or complete raw TLV packets.
 * TS is zero so zero-initialized TS values keep their meaning. */
typedef enum { KIRINO_DVR_TRANSPORT_TS, KIRINO_DVR_TRANSPORT_TLV } KirinoDVRTransport;

typedef struct {
  int64_t pts90k;
  uint64_t pes_offset; /* UINT64_MAX for a time-only seek request. */
} KirinoDVRTSCoordinate;

/* MMT/TLV coordinates: pts counts the position's timescale on the history
 * index timeline; tlv_offset is the access unit's first retained TLV byte, or
 * UINT64_MAX for a time-only request. */
typedef struct {
  int64_t pts;
  uint64_t tlv_offset;
} KirinoDVRTLVCoordinate;

typedef struct {
  uint64_t dvr_id;
  KirinoSourceID source;
  uint64_t timeline_epoch;
  KirinoServiceID service;
  uint64_t index_revision;
  KirinoDVRTransport transport;
  int32_t timescale; /* 90000 for TS; the parser's rational timescale for TLV. */

  union {
    KirinoDVRTSCoordinate ts;
    KirinoDVRTLVCoordinate tlv;
  };
} KirinoDVRPosition;

typedef struct {
  KirinoDVRPosition begin, end;
} KirinoDVRRange;

typedef enum { KIRINO_DVR_ROLLING, KIRINO_DVR_ACTIVE, KIRINO_DVR_SEALED } KirinoDVRWindowState;

typedef struct {
  KirinoDVRReason reason;
  KirinoDVRWindowState state;
  KirinoDVRPosition anchor;
  uint64_t begin_offset, limit_offset, accepted_end, playable_end;
} KirinoDVRWindowResult;

typedef struct {
  uint64_t used_bytes, reserved_bytes, peak_bytes;
} KirinoDVRMemoryUsage;

typedef struct {
  uint64_t dvr_id;
  KirinoSourceID source, raw_source;
  uint64_t reception_id, connection_revision, reader_count, job_count;
  bool history_enabled, finished;
  KirinoDVRReason reason;
  KirinoDVRWindowResult window;
  KirinoDVRMemoryUsage memory;
  KirinoDVRLimits limits;
  uint64_t snapshot_bytes, reader_bytes, export_pin_bytes;
  KirinoDVRHistoryEnd last_history_end;
  /* Chosen from the first fed bytes; TS until then. */
  KirinoDVRTransport transport;
  bool transport_identified;
} KirinoDVRStatus;

KirinoStatus kirino_dvr_status(KirinoDVR *, KirinoDVRStatus *);
/* Copies the current window's end event only while the window is sealed. */
bool kirino_dvr_sealed_history_end(KirinoDVR *, KirinoDVRHistoryEnd *);

typedef enum {
  KIRINO_DVR_NORMALIZED_TS,
  KIRINO_DVR_RAW_HTTP,
  KIRINO_DVR_NORMALIZED_TLV
} KirinoDVRCoordinateKind;

/* An MMT reader starts at a complete TLV packet from which a new parser
 * reacquires the IP header context, signalling and the access point. A demux
 * opened on it continues the history index timeline. */
typedef struct {
  KirinoTime target;
  bool has_timeline_origin;
  int64_t timeline_origin_us;
} KirinoDVRTLVClock;

typedef struct {
  KirinoDVRCoordinateKind coordinate_kind;
  uint64_t dvr_id;
  KirinoSourceID source;
  KirinoServiceID service;
  uint64_t timeline_epoch, bootstrap_begin, bootstrap_end, pcr_offset; /* pcr_offset: TS only. */
  uint64_t raw_pcr90k;                                                 /* TS only. */
  int64_t expanded_pcr90k, target_pts90k;                              /* TS only. */
  uint16_t ts_service_id;                                              /* TS only. */
  KirinoDVRTransport transport;
  KirinoDVRTLVClock tlv; /* TLV only. */
} KirinoDVRClockBinding;

typedef struct {
  KirinoDVRReason reason;
  KirinoDVRReader *reader; /* Owned when non-NULL. */
  KirinoDVRPosition requested, access_point;
  KirinoDVRClockBinding clock;
} KirinoDVRReaderResult;
typedef struct KirinoDVRPreparedEntry KirinoDVRPreparedEntry;

typedef struct {
  KirinoDVRReader *reader; /* Borrowed until commit. Not readable before commit. */
  KirinoDVRSnapshot *snapshot;
  KirinoDVRPosition requested, access_point;
  KirinoDVRClockBinding clock;
  KirinoDVRWindowResult prepared_window;
  uint64_t history_generation;
} KirinoDVRPreparedEntryView;

typedef struct {
  KirinoDVRReader *reader;     /* Owned when non-NULL. */
  KirinoDVRSnapshot *snapshot; /* Owned when non-NULL. */
  KirinoDVRPosition requested, access_point;
  KirinoDVRClockBinding clock;
  KirinoDVRWindowResult window;
  uint64_t history_generation;
} KirinoDVREntryResult;

KirinoStatus kirino_dvr_entry_prepare(KirinoDVR *, const KirinoDVRPosition *,
                                      KirinoDVRPreparedEntry **, KirinoDVRFailureDetail *);
const KirinoDVRPreparedEntryView *kirino_dvr_entry_view(const KirinoDVRPreparedEntry *);
KirinoStatus kirino_dvr_entry_commit(KirinoDVRPreparedEntry *, KirinoDVREntryResult *,
                                     KirinoDVRFailureDetail *);
void kirino_dvr_entry_abort(KirinoDVRPreparedEntry *);
void kirino_dvr_entry_release(KirinoDVRPreparedEntry *);
uint64_t kirino_dvr_entry_suspend(KirinoDVR *);
KirinoStatus kirino_dvr_entry_restore_admission(KirinoDVR *, uint64_t expected_revision);

typedef struct {
  uint64_t reception_id, connection_revision;
  KirinoObservationID raw_observation;
  uint16_t ts_service_id;          /* TS only. */
  uint64_t pes_offset, raw_pts90k; /* TS only. */
  KirinoDVRTransport transport;
  /* TLV only: the presented sample's time on the playback timeline and its
   * first raw input byte. The playback timeline origin converts the time to
   * the history index timeline. */
  KirinoTime tlv_time;
  uint64_t tlv_raw_offset;
  bool has_timeline_origin;
  int64_t timeline_origin_us;
} KirinoDVRSourcePosition;

typedef struct {
  KirinoDVRReason reason;
  KirinoDVRPosition position;
} KirinoDVRPositionResult;

KirinoStatus kirino_dvr_resolve_source_position(KirinoDVR *, const KirinoDVRSourcePosition *,
                                                KirinoDVRPositionResult *,
                                                KirinoDVRFailureDetail *detail);
KirinoStatus kirino_dvr_restart_bound(KirinoDVR *, KirinoSourceID, uint64_t reception,
                                      uint64_t revision, KirinoDVRFailureDetail *);
KirinoStatus kirino_dvr_clear(KirinoDVR *, bool preserve_reception, KirinoDVRFailureDetail *detail);

typedef struct {
  KirinoDVRPosition scope;
  bool has_video, has_audio;
  uint16_t video_pid, audio_pid; /* TS only. */
  /* TLV only: history index tracks; zero selects the scoped service's
   * indexed tracks of that kind. */
  KirinoTrackID video_track, audio_track;
} KirinoDVRPlaybackSelection;

typedef struct {
  KirinoDVRReason reason;
  KirinoDVRPosition begin, edge;
  bool completed;
  /* Live edge minus current, truncated to 90 kHz for progress reporting.
   * Valid after a position comparison, including when current is ahead.
   * A plain live-edge query leaves it invalid. */
  KirinoTime gap;
} KirinoDVREdgeResult;

KirinoStatus kirino_remote_cache_create(KirinoSourceIdentity *, uint64_t past_bytes,
                                        const KirinoDVRLimits *, KirinoRemoteCache **,
                                        KirinoDVRFailureDetail *detail);
void kirino_remote_cache_retain(KirinoRemoteCache *);
void kirino_remote_cache_release(KirinoRemoteCache *);
void kirino_remote_cache_cancel(KirinoRemoteCache *);
/* Snapshot of the nonempty raw byte interval [begin, end) in the current ring.
 * False if unavailable. The snapshot neither pins bytes nor guarantees a seek. */
bool kirino_remote_cache_retained_range(KirinoRemoteCache *, uint64_t *begin, uint64_t *end);
KirinoStatus kirino_remote_cache_feed(KirinoRemoteCache *, const uint8_t *, size_t,
                                      uint64_t raw_offset, KirinoDVRFailureDetail *detail);
KirinoStatus kirino_remote_cache_reader_create(KirinoRemoteCache *, KirinoTime,
                                               KirinoDVRReaderResult *,
                                               KirinoDVRFailureDetail *detail);
KirinoReadResult kirino_remote_cache_copy(KirinoRemoteCache *, uint64_t raw_offset, uint8_t *,
                                          size_t);
KirinoStatus kirino_dvr_live_edge(KirinoDVR *, const KirinoDVRPlaybackSelection *,
                                  KirinoDVREdgeResult *, KirinoDVRFailureDetail *detail);
/* current is on the timeline of selection.scope; tolerance is at most 0.5 s. */
KirinoStatus kirino_dvr_complete_catch_up(KirinoDVR *, const KirinoDVRPlaybackSelection *,
                                          KirinoTime current, KirinoTime tolerance,
                                          KirinoDVREdgeResult *, KirinoDVRFailureDetail *detail);
KirinoStatus kirino_dvr_resume_rolling(KirinoDVR *, KirinoDVRFailureDetail *detail);
KirinoStatus kirino_dvr_reader_create(KirinoDVR *, const KirinoDVRPosition *,
                                      KirinoDVRReaderResult *, KirinoDVRFailureDetail *detail);
KirinoSource kirino_dvr_reader_source(KirinoDVRReader *); /* Borrowed callbacks. */
KirinoDVRReason kirino_dvr_reader_reason(const KirinoDVRReader *);
void kirino_dvr_reader_interrupt(KirinoDVRReader *);
/* True when a read now would wait for more retained input. */
bool kirino_dvr_reader_would_wait(KirinoDVRReader *);
void kirino_dvr_reader_retain(KirinoDVRReader *);
void kirino_dvr_reader_release(KirinoDVRReader *);
/* 同じリーダーの時計bindingを設定済みのTS解析へ、DVRが観測した先頭情報をコピーする。
 * 解析のfeed後も呼べる。リーダーの位置、解析の入力・PTSは変更しない。
 * 未確定はAGAIN、所有範囲の不一致はSOURCE_CHANGED、コピーの資源不足はLIMITを返す。
 * 解析への他の操作とは直列に呼ぶ。コピーの保持量は解析側の予算で計上する。 */
KirinoStatus kirino_dvr_reader_update_recording_origin(KirinoDVRReader *, KirinoAnalysis *);
/* 確定済みのライブMMT先頭情報を、同じ受信のDVRリーダー用解析へ渡す。
 * 入力前だけ呼べる。OKはシードの保留登録を示し、実際の選択・経路・
 * タイムラインがdemuxで一致してから採用する。不足はAGAIN、不一致は
 * SOURCE_CHANGED、任意の保持上限はLIMIT。通常の異入力シードは許可しない。 */
KirinoStatus kirino_dvr_reader_seed_live_recording_origin(KirinoDVRReader *, KirinoAnalysis *,
                                                          const KirinoRecordingOrigin *,
                                                          uint64_t old_reception_id,
                                                          uint64_t old_connection_revision);

typedef struct {
  uint64_t dvr_id;
  KirinoSourceID source;
  uint64_t index_revision, retained_begin, retained_end;
  const KirinoDVRRange *ranges;
  size_t range_count;
  KirinoDVRReason reason;
  bool finished;
  uint64_t used_bytes, reserved_bytes, peak_bytes;
  KirinoDVRWindowResult window;
  bool history_enabled;
} KirinoDVRSnapshotView;

KirinoStatus kirino_dvr_snapshot(KirinoDVR *, KirinoDVRSnapshot **, KirinoDVRFailureDetail *detail);
const KirinoDVRSnapshotView *kirino_dvr_snapshot_view(const KirinoDVRSnapshot *);
void kirino_dvr_snapshot_retain(KirinoDVRSnapshot *);
void kirino_dvr_snapshot_release(KirinoDVRSnapshot *);
KirinoStatus kirino_dvr_position(const KirinoDVRSnapshot *, size_t range_index, KirinoTime,
                                 KirinoDVRPosition *, KirinoDVRFailureDetail *detail);

typedef struct {
  bool synchronize_to_storage;
} KirinoTSWriteOptions;

typedef enum {
  KIRINO_TS_COMPLETED,
  KIRINO_TS_FINISHED,
  KIRINO_TS_CANCELLED,
  KIRINO_TS_INPUT_ENDED,
  KIRINO_TS_INPUT_FAILED,
  KIRINO_TS_QUEUE_LIMIT,
  KIRINO_TS_OPEN_FAILED,
  KIRINO_TS_WRITE_FAILED,
  KIRINO_TS_FLUSH_FAILED,
  KIRINO_TS_CLOSE_FAILED,
  KIRINO_TS_STORAGE_SYNC_FAILED
} KirinoTSWriteEnd;

typedef struct {
  KirinoSourceID source;
  uint64_t transport_epoch, begin_offset, end_offset;
  bool has_observed_time;
  KirinoDVRRange observed_time;
} KirinoTSSavedRange;

typedef enum { KIRINO_DVR_RECORD_LIVE_EDGE, KIRINO_DVR_RECORD_POSITION } KirinoDVRRecordingKind;

typedef struct {
  KirinoDVRRecordingKind kind;
  KirinoDVRPosition position;
} KirinoDVRRecordingStart;

typedef struct {
  uint64_t job_id;
  /** Normalized packet acquisition; independent of SI observer acquisitions. */
  KirinoObservationID source_observation;
  bool recording, live_edge;
  /** Original bootstrap proven at admission; live-edge bytes may lack it. */
  KirinoDVRReason bootstrap_reason;
  uint64_t unsaved_accepted_bytes;
  const KirinoTSSavedRange *saved_ranges;
  size_t saved_range_count;
  KirinoDVRRange requested_range, actual_range;
  bool has_actual_range;
  /* TLV saves original TLV packets; complete_packet_bytes ends on a whole one. */
  KirinoDVRTransport transport;
  uint64_t begin_offset, end_offset, complete_packet_bytes, file_size;
  bool destination_created, partial_file;
  KirinoTSWriteEnd end;
  int io_errno, flush_errno, close_errno, sync_errno;
  bool flush_completed, close_completed, storage_sync_completed;
  const char *destination;
} KirinoTSWriteResultView;

KirinoStatus kirino_dvr_export_create(KirinoDVR *, const KirinoDVRRange *, const char *,
                                      const KirinoTSWriteOptions *, KirinoTSWriteJob **,
                                      KirinoDVRFailureDetail *detail);
KirinoStatus kirino_dvr_record_create(KirinoDVR *, const KirinoDVRRecordingStart *, const char *,
                                      const KirinoTSWriteOptions *, KirinoTSWriteJob **,
                                      KirinoDVRFailureDetail *detail);
KirinoStatus kirino_ts_write_job_finish(KirinoTSWriteJob *, KirinoDVRFailureDetail *detail);
KirinoStatus kirino_ts_write_job_step(KirinoTSWriteJob *, KirinoDVRFailureDetail *detail);
/* Drives the writer until its terminal result is available. May block on file
 * I/O or recording input. Finish and cancel may be called from another thread. */
KirinoStatus kirino_ts_write_job_run(KirinoTSWriteJob *, KirinoDVRFailureDetail *detail);
void kirino_ts_write_job_cancel(KirinoTSWriteJob *);
KirinoStatus kirino_ts_write_job_result(KirinoTSWriteJob *, KirinoTSWriteResult **,
                                        KirinoDVRFailureDetail *detail);
void kirino_ts_write_job_retain(KirinoTSWriteJob *);
void kirino_ts_write_job_release(KirinoTSWriteJob *);
const KirinoTSWriteResultView *kirino_ts_write_result_view(const KirinoTSWriteResult *);
void kirino_ts_write_result_retain(KirinoTSWriteResult *);
void kirino_ts_write_result_release(KirinoTSWriteResult *);

/* Limits count retained page capacity, not a duration or a process RSS limit.
 * A zero past limit disables history regardless of the future limit. */
KirinoStatus kirino_dvr_create(KirinoSourceIdentity *, const KirinoDVRLimits *, KirinoDVR **,
                               KirinoDVRFailureDetail *detail);
KirinoSourceIdentity *kirino_dvr_identity(KirinoDVR *); /* Borrowed, immutable. */
KirinoStatus kirino_dvr_window(KirinoDVR *, KirinoDVRWindowResult *);
KirinoStatus kirino_dvr_memory_usage(KirinoDVR *, KirinoDVRMemoryUsage *);
KirinoStatus kirino_remote_cache_memory_usage(KirinoRemoteCache *, KirinoDVRMemoryUsage *);
KirinoStatus kirino_dvr_bind_source(KirinoDVR *, KirinoSourceID raw_source, uint64_t reception_id,
                                    uint64_t connection_revision, KirinoDVRFailureDetail *detail);
/* Resume after capture was detached. Requires the same binding, sealed or disabled
 * history, and no active/draining recording. Retained history and readers survive.
 * Discards partial framing; the next feed establishes the new raw byte offset. */
KirinoStatus kirino_dvr_resume_capture(KirinoDVR *, KirinoSourceID raw_source,
                                       uint64_t reception_id, uint64_t connection_revision,
                                       KirinoDVRFailureDetail *detail);
/* source_offset is the byte position in the received stream. A forward gap
 * discards a partial packet and starts a new history timeline. */
KirinoStatus kirino_dvr_feed(KirinoDVR *, const uint8_t *, size_t, uint64_t source_offset,
                             KirinoDVRFailureDetail *detail);
KirinoStatus kirino_dvr_finish(KirinoDVR *, KirinoDVRReason, KirinoDVRFailureDetail *detail);
void kirino_dvr_cancel(KirinoDVR *);
void kirino_dvr_retain(KirinoDVR *);
void kirino_dvr_release(KirinoDVR *);
KirinoStatus kirino_dvr_reserve_bytes(KirinoDVR *, size_t, KirinoDVRBytes **,
                                      KirinoDVRFailureDetail *detail);
void kirino_dvr_bytes_retain(KirinoDVRBytes *);
void kirino_dvr_bytes_release(KirinoDVRBytes *);
#ifdef __cplusplus
}
#endif
#endif
