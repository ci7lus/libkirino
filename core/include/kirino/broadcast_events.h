/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_BROADCAST_EVENTS_H
#define KIRINO_BROADCAST_EVENTS_H
#include "broadcast.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoRawPage KirinoRawPage;

typedef enum {
  KIRINO_BROADCAST_RAW_JOURNAL = 1,
  KIRINO_BROADCAST_EVENT_JOURNAL = 2,
  KIRINO_BROADCAST_CHANGE_JOURNAL = 3
} KirinoBroadcastJournal;

typedef struct {
  KirinoObservationID observation;
  uint64_t request_revision;
  KirinoBroadcastJournal journal;
  uint64_t next_sequence;
  uint64_t filter_identity, loss_revision;
  bool resynchronizing;
} KirinoBroadcastCursor;

enum {
  KIRINO_BROADCAST_GAP_OVERFLOW = 1u,
  KIRINO_BROADCAST_GAP_EVICTED = 2u,
  KIRINO_BROADCAST_GAP_SOURCE_CHANGED = 4u,
  KIRINO_BROADCAST_GAP_REQUEST_CHANGED = 8u,
  KIRINO_BROADCAST_GAP_DISABLED = 16u,
  KIRINO_BROADCAST_GAP_DEDUPLICATION_LOST = 32u,
  KIRINO_BROADCAST_GAP_TRANSPORT = 64u,
  KIRINO_BROADCAST_GAP_INVALID = 128u
};

typedef struct {
  uint32_t reasons;
  bool has_lost_range;
  uint64_t first_lost_sequence, last_lost_sequence;
  uint64_t first_available_sequence, last_available_sequence;
} KirinoBroadcastGap;
typedef struct KirinoBroadcastDelta KirinoBroadcastDelta;

typedef struct {
  KirinoModuleKey key;
  KirinoBroadcastAccessState state;
  uint32_t reasons;
  uint64_t metadata_revision;
  size_t resource_count;
  bool deleted;
} KirinoBroadcastModuleChange;

typedef struct {
  KirinoModuleKey key;
  uint32_t declared_size; /* Transmitted wire size; zero means unknown. */
} KirinoBroadcastDIIModuleView;

typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  uint64_t request_revision, content_revision;
  uint16_t service_id, pid;
  uint8_t component_tag;
  KirinoAcquisitionItem acquisition;
  bool has_dii, deleted;
  uint32_t download_id, transaction_id;
  uint8_t data_event_id;
  uint16_t block_size;
  bool has_return_to_entry_flag, return_to_entry_flag;
  const KirinoBroadcastDIIModuleView *modules;
  size_t module_count;
} KirinoBroadcastDIIComponentView;

typedef struct {
  KirinoBroadcastSummary summary;
  KirinoBroadcastCursor next_cursor;
  KirinoBroadcastGap gap;
  bool resync_required, catalog_changed;
  const KirinoBroadcastSnapshotView *catalog;
  const KirinoBroadcastModuleChange *modules;
  size_t module_count;
  /* Borrowed from this delta owner. A full read includes unobserved components;
     changes coalesce each touched component into its complete current roster.
     These are replacement snapshots, not ordered DII history. AVAILABLE with
     has_dii means accepted membership, independently of body progress. A deleted
     component is distinct from an accepted DII with zero modules. */
  const KirinoBroadcastDIIComponentView *diis;
  size_t dii_count;
} KirinoBroadcastDeltaView;

/* NULL cursor requests an atomic current roster/catalog and future cursor.
   A supplied cursor reads bounded changes. Gaps require an explicit full read;
   returning that cursor to changes does not acknowledge a gap. */
KirinoStatus kirino_broadcast_changes(KirinoBroadcast *, const KirinoBroadcastCursor *,
                                      KirinoBroadcastDelta **);
void kirino_broadcast_delta_retain(KirinoBroadcastDelta *);
void kirino_broadcast_delta_release(KirinoBroadcastDelta *);
const KirinoBroadcastDeltaView *kirino_broadcast_delta_view(const KirinoBroadcastDelta *);
const KirinoBroadcastSnapshot *kirino_broadcast_delta_catalog(const KirinoBroadcastDelta *);
KirinoStatus kirino_broadcast_delta_reserve_copied_bytes(const KirinoBroadcastDelta *, size_t,
                                                         KirinoInformationBytes **);

typedef enum {
  KIRINO_RAW_INTEGRITY_CHECKED,
  KIRINO_RAW_INTEGRITY_NOT_PRESENT,
  KIRINO_RAW_INTEGRITY_UNCHECKED
} KirinoRawIntegrity;

typedef struct {
  uint16_t pid;
  uint8_t table_id;
  uint64_t sequence, source_offset, completion_source_offset;
  bool complete, gap_before, has_extended_header;
  uint16_t table_id_extension;
  uint8_t version, section_number, last_section_number;
  bool current_next;
  KirinoRawIntegrity integrity;
  const uint8_t *bytes;
  size_t size;
} KirinoRawSectionView;

typedef enum {
  KIRINO_RAW_PAGE_END,
  KIRINO_RAW_COUNT_LIMIT,
  KIRINO_RAW_BYTE_LIMIT,
  KIRINO_RAW_DEADLINE,
  KIRINO_RAW_DISABLED,
  KIRINO_RAW_STALE
} KirinoRawPageEnd;

typedef struct {
  KirinoBroadcastCursor cursor;
  bool has_cursor, resynchronize;
  bool has_pid, has_table_id;
  uint16_t pid;
  uint8_t table_id;
  size_t max_sections, max_bytes;
  uint64_t deadline_uptime_ns;
} KirinoRawRequest;

typedef struct {
  KirinoBroadcastCursor next_cursor;
  KirinoBroadcastGap gap;
  KirinoAcquisitionItem coverage;
  KirinoRawPageEnd end;
  bool has_more;
  const KirinoRawSectionView *sections;
  size_t section_count;
  uint64_t diagnostic_revision;
} KirinoRawPageView;
typedef struct KirinoBroadcastEventPage KirinoBroadcastEventPage;
typedef struct KirinoBroadcastBaseline KirinoBroadcastBaseline;

typedef enum {
  KIRINO_BROADCAST_EVENT_SEMANTIC,
  KIRINO_BROADCAST_EVENT_NPT_REFERENCE
} KirinoBroadcastEventKind;

typedef enum {
  KIRINO_BROADCAST_TIME_IMMEDIATE,
  KIRINO_BROADCAST_TIME_UTC_JST_MJD,
  KIRINO_BROADCAST_TIME_NPT,
  KIRINO_BROADCAST_TIME_RELATIVE,
  KIRINO_BROADCAST_TIME_UNKNOWN
} KirinoBroadcastEventTimeKind;

typedef struct {
  KirinoBroadcastEventTimeKind kind;
  uint8_t raw_mode;
  uint64_t raw_value;
  const uint8_t *raw_bytes;
  size_t raw_size;
} KirinoBroadcastEventTimeView;

typedef struct {
  uint8_t content_id;
  bool post_discontinuity;
  uint64_t stc_reference_90khz;
  int64_t npt_reference;
  int16_t scale_numerator, scale_denominator;
} KirinoBroadcastNPTView;

/* Pure TS event-time decoding and presentation eligibility. Times use exact
   rational arithmetic; invalid clock values remain pending. */
typedef enum {
  KIRINO_EVENT_TIME_IMMEDIATE,
  KIRINO_EVENT_TIME_RECORDING_POSITION,
  KIRINO_EVENT_TIME_RECORDING_UTC,
  KIRINO_EVENT_TIME_BROADCAST_UTC,
  KIRINO_EVENT_TIME_NPT,
  KIRINO_EVENT_TIME_RELATIVE,
  KIRINO_EVENT_TIME_UNKNOWN
} KirinoEventTimeKind;

typedef struct {
  KirinoEventTimeKind kind;
  KirinoTime time;
  uint64_t raw_value;
  uint8_t raw_mode;
} KirinoEventTime;

typedef enum {
  KIRINO_EVENT_PENDING,
  KIRINO_EVENT_DUE,
  KIRINO_EVENT_UNSUPPORTED
} KirinoEventEligibility;

typedef struct {
  KirinoTime position, recording_position, utc_lower, program_start_utc;
  uint64_t source_offset, interval_first_pcr_offset, stc_90khz;
  bool paused, recording_utc_bounded, has_stc;
} KirinoEventClock;

KirinoEventTime kirino_broadcast_event_time_decode(KirinoBroadcastEventTimeView);
/* DUE denotes a successfully projected value; pending/unsupported leave the
   output untouched. Scope and active presentation epochs belong to the caller. */
KirinoEventEligibility kirino_broadcast_npt_project(KirinoBroadcastNPTView, uint64_t stc_90khz,
                                                    int64_t *value);
KirinoEventEligibility
kirino_broadcast_event_time_eligibility(KirinoEventTime, uint64_t completion_source_offset,
                                        KirinoEventClock, const KirinoBroadcastNPTView *,
                                        bool has_reference_completion_offset,
                                        uint64_t reference_completion_offset);

typedef struct {
  KirinoBroadcastEventKind kind;
  KirinoBroadcastStamp stamp;
  KirinoServiceID service;
  uint16_t pid, group_id, descriptor_ordinal;
  uint8_t component_tag, data_event_id, version;
  uint64_t sequence;
  uint64_t section_first_sequence, section_last_sequence;
  bool has_source_offset, has_completion_source_offset;
  uint64_t source_offset, completion_source_offset;
  KirinoBroadcastEventTimeView time;
  uint8_t message_type;
  uint16_t message_id;
  const uint8_t *private_bytes;
  size_t private_size;
  KirinoBroadcastNPTView npt;
} KirinoBroadcastEventView;

typedef enum {
  KIRINO_BROADCAST_EVENT_PAGE_END,
  KIRINO_BROADCAST_EVENT_COUNT_LIMIT,
  KIRINO_BROADCAST_EVENT_STALE,
  KIRINO_BROADCAST_EVENT_DISABLED
} KirinoBroadcastEventPageEnd;

typedef struct {
  KirinoBroadcastCursor next_cursor;
  KirinoBroadcastGap gap;
  KirinoAcquisitionItem coverage;
  KirinoBroadcastEventPageEnd end;
  bool has_more;
  const KirinoBroadcastEventView *events;
  size_t event_count;
} KirinoBroadcastEventPageView;

typedef struct {
  KirinoBroadcastStamp stamp;
  KirinoBroadcastCursor cursor;
  KirinoAcquisitionItem coverage;
  const KirinoBroadcastSnapshotView *catalog;
  const KirinoBroadcastEventView *npt_references;
  size_t npt_reference_count;
  KirinoBroadcastAccessState state;
} KirinoBroadcastBaselineView;

/* Pages contain owned observations in descriptor order. A null cursor starts
   retained history; a loss remains explicit until atomic resynchronization. */
KirinoStatus kirino_broadcast_events(KirinoBroadcast *, const KirinoBroadcastCursor *,
                                     size_t max_events, KirinoBroadcastEventPage **);
KirinoStatus kirino_broadcast_event_page_reserve_copied_bytes(const KirinoBroadcastEventPage *,
                                                              size_t, KirinoInformationBytes **);
KirinoStatus kirino_broadcast_baseline_reserve_copied_bytes(const KirinoBroadcastBaseline *, size_t,
                                                            KirinoInformationBytes **);
void kirino_broadcast_event_page_retain(KirinoBroadcastEventPage *);
void kirino_broadcast_event_page_release(KirinoBroadcastEventPage *);
const KirinoBroadcastEventPageView *
kirino_broadcast_event_page_view(const KirinoBroadcastEventPage *);
/* Captures current catalog/NPT evidence and a future cursor in one transaction.
   The baseline contains no historical semantic operations. Views are borrowed
   from this owner and remain readable after producer destruction. */
KirinoStatus kirino_broadcast_resynchronize(KirinoBroadcast *, KirinoBroadcastBaseline **);
void kirino_broadcast_baseline_retain(KirinoBroadcastBaseline *);
void kirino_broadcast_baseline_release(KirinoBroadcastBaseline *);
const KirinoBroadcastBaselineView *kirino_broadcast_baseline_view(const KirinoBroadcastBaseline *);
/* Same monotonic clock domain as deadline_uptime_ns; zero deadline is unset. */
uint64_t kirino_broadcast_uptime_ns(void);
/* Nonblocking. Zero item/byte budgets do not skip a matching observation.
   Resynchronization starts at the available baseline. A truncated baseline
   keeps loss sticky until all its pages have been read without a new loss. */
KirinoStatus kirino_broadcast_raw(KirinoBroadcast *, const KirinoRawRequest *, KirinoRawPage **);
void kirino_raw_page_retain(KirinoRawPage *);
void kirino_raw_page_release(KirinoRawPage *);
const KirinoRawPageView *kirino_raw_page_view(const KirinoRawPage *);
#ifdef __cplusplus
}
#endif
#endif
