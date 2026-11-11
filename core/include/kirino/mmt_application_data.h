/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MMT_APPLICATION_DATA_H
#define KIRINO_MMT_APPLICATION_DATA_H
#include "analysis.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoMMTApplicationData KirinoMMTApplicationData;
typedef struct KirinoMMTApplicationPage KirinoMMTApplicationPage;

typedef struct {
  size_t max_history;        /* Zero selects 64 changes. */
  size_t max_retained_bytes; /* Zero selects 8 MiB, including retained pages.
                               Must cover the collector and a one-change page. */
} KirinoMMTApplicationLimits;

typedef struct {
  uint64_t collector_id, request_revision;
  KirinoObservationID observation;
  uint64_t sequence;
} KirinoMMTApplicationCursor;

typedef struct {
  uint64_t collector_id, request_revision;
  KirinoObservationID observation;
  KirinoServiceID service;
  uint64_t ait_incarnation;
  uint8_t wire_version;
} KirinoMMTApplicationReceipt;

typedef enum {
  KIRINO_MMT_APPLICATION_ENTRY_NONE,
  KIRINO_MMT_APPLICATION_ENTRY_BROADCAST,
  KIRINO_MMT_APPLICATION_ENTRY_HTTP
} KirinoMMTApplicationEntryKind;

typedef struct {
  KirinoMMTApplicationEntryKind kind;

  union {
    struct {
      KirinoBytesView base_directory, initial_path;
    } broadcast;

    KirinoBytesView http_url;
  } value;
} KirinoMMTApplicationEntryView;

typedef struct {
  uint16_t id;
  uint8_t major, minor, micro;
} KirinoMMTApplicationProfileView;

typedef enum {
  KIRINO_MMT_APPLICATION_PERMISSION_MISSING,
  KIRINO_MMT_APPLICATION_PERMISSION_INVALID,
  KIRINO_MMT_APPLICATION_PERMISSION_DECLARED
} KirinoMMTApplicationPermissionState;

typedef struct {
  uint16_t bitmap;
  /* An explicit rule with no URLs covers all managed URLs. */
  const KirinoBytesView *managed_urls;
  size_t managed_url_count;
} KirinoMMTApplicationPermissionView;

typedef struct {
  uint16_t organization_id;
  uint32_t application_id;
  uint8_t control_code;
  bool has_present_application_priority, present_application_priority;
  const KirinoMMTApplicationProfileView *profiles;
  size_t profile_count;
  KirinoMMTApplicationPermissionState permission_state;
  const KirinoMMTApplicationPermissionView *permissions;
  size_t permission_count;
  KirinoMMTApplicationEntryView entry;
} KirinoMMTApplicationView;

typedef struct {
  KirinoMMTContextView context;
  uint64_t flow_generation;
  uint16_t ait_packet;
  bool dt_message_flag, has_dt_packet;
  uint16_t dt_packet;
  uint64_t dt_incarnation; /* Zero without a valid DT route. */
  /* Raw MPT value: 0 = 1920x1080, 1 = 3840x2160, 2 = 7680x4320. */
  uint8_t document_resolution;
} KirinoMMTApplicationRouteView;

typedef struct {
  KirinoServiceID service; /* The requested service; zero after detach. */
  bool has_route, has_ait;
  KirinoMMTApplicationRouteView route;
  KirinoMMTApplicationReceipt receipt;
  const KirinoMMTApplicationView *applications;
  size_t application_count;
} KirinoMMTApplicationStateView;

typedef enum {
  KIRINO_MMT_APPLICATION_ROUTE,
  KIRINO_MMT_APPLICATION_AIT
} KirinoMMTApplicationChangeKind;

typedef struct {
  KirinoMMTApplicationChangeKind kind;
  uint64_t sequence;
  KirinoMMTApplicationStateView state;
} KirinoMMTApplicationChangeView;

typedef enum {
  KIRINO_MMT_APPLICATION_BASELINE,
  KIRINO_MMT_APPLICATION_CHANGES,
  KIRINO_MMT_APPLICATION_GAP
} KirinoMMTApplicationPageKind;

typedef enum {
  KIRINO_MMT_APPLICATION_NO_GAP,
  KIRINO_MMT_APPLICATION_HISTORY_LOST,
  KIRINO_MMT_APPLICATION_REQUEST_CHANGED,
  KIRINO_MMT_APPLICATION_ACQUISITION_CHANGED,
  KIRINO_MMT_APPLICATION_PUBLICATION_LOST
} KirinoMMTApplicationGap;

typedef struct {
  KirinoMMTApplicationPageKind kind;
  KirinoMMTApplicationGap gap;
  /* Current collector status (or the lost publication's status for its GAP).
   * A detached collector reports CANCELLED; KIRINO_LIMIT here means that
   * the collector could not retain a publication. */
  KirinoStatus status;
  KirinoMMTApplicationCursor next;               /* Valid for BASELINE and CHANGES. */
  KirinoMMTApplicationStateView baseline;        /* Valid for BASELINE. */
  const KirinoMMTApplicationChangeView *changes; /* Valid for CHANGES. */
  size_t change_count;
} KirinoMMTApplicationPageView;

KirinoStatus kirino_mmt_application_data_create(const KirinoMMTApplicationLimits *,
                                                KirinoMMTApplicationData **);
void kirino_mmt_application_data_retain(KirinoMMTApplicationData *);
void kirino_mmt_application_data_release(KirinoMMTApplicationData *);

/* Call on the same serial owner as analysis_feed/finish/begin_epoch. The analysis
 * retains the collector. Pass NULL to detach; a collector can be attached to one
 * analysis at a time. A non-NULL attachment requires a canonical MMT service
 * from this source. A new attachment waits for a fresh MPT on that service.
 * Successful EOF preserves current data until detach or analysis destruction. */
KirinoStatus kirino_analysis_set_mmt_application_data(KirinoAnalysis *, KirinoMMTApplicationData *,
                                                      KirinoServiceID);

/* Concurrent with analysis input and other readers. Pass NULL for an atomic
 * baseline; after a gap discard the cursor and read a baseline again. Each
 * change page contains the earliest changes that fit. Continue from next
 * until AGAIN means caught up. LIMIT means the budget could not fit even
 * one requested change, baseline or gap page. A returned page and all its
 * views remain readable until released. */
KirinoStatus kirino_mmt_application_data_read(KirinoMMTApplicationData *,
                                              const KirinoMMTApplicationCursor *,
                                              KirinoMMTApplicationPage **);
/* A receipt stays current across DT-only and resolution changes. Check it
 * before adopting a delayed result. This does not validate broadcast files. */
bool kirino_mmt_application_data_is_current(const KirinoMMTApplicationData *,
                                            const KirinoMMTApplicationReceipt *);

const KirinoMMTApplicationPageView *
kirino_mmt_application_page_view(const KirinoMMTApplicationPage *);
void kirino_mmt_application_page_retain(KirinoMMTApplicationPage *);
void kirino_mmt_application_page_release(KirinoMMTApplicationPage *);

#ifdef __cplusplus
}
#endif
#endif
