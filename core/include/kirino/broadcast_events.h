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
