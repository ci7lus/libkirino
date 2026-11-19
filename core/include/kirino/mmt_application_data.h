/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MMT_APPLICATION_DATA_H
#define KIRINO_MMT_APPLICATION_DATA_H
#include "analysis.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoMMTApplicationData KirinoMMTApplicationData;
typedef struct KirinoMMTApplicationPage KirinoMMTApplicationPage;
typedef struct KirinoMMTApplicationResource KirinoMMTApplicationResource;

typedef struct {
  size_t max_history;        /* Zero selects 64 changes. */
  size_t max_retained_bytes; /* Zero selects 8 MiB, including retained pages.
                               Must cover the collector and a one-change page. */
  size_t max_resource_bytes; /* Zero selects 32 MiB for published files and their handles. */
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
  uint64_t completion_offset;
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
  KIRINO_MMT_APPLICATION_DESCRIPTOR_MISSING,
  KIRINO_MMT_APPLICATION_DESCRIPTOR_INVALID,
  KIRINO_MMT_APPLICATION_DESCRIPTOR_DECLARED
} KirinoMMTApplicationDescriptorState;

typedef struct {
  KirinoMMTApplicationDescriptorState state;
  uint8_t visibility; /* Raw two-bit value, including reserved 2. */
  bool service_bound, present_application_priority;
  uint8_t application_priority;
  const KirinoMMTApplicationProfileView *profiles;
  size_t profile_count;
} KirinoMMTApplicationDescriptorView;

typedef enum {
  KIRINO_MMT_APPLICATION_RECORDING_SUPPORTED,
  KIRINO_MMT_APPLICATION_RECORDING_UNSUPPORTED
} KirinoMMTApplicationRecordingSupport;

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
  KirinoMMTApplicationDescriptorView descriptor;
  KirinoMMTApplicationRecordingSupport recording_support;
  KirinoMMTApplicationPermissionState permission_state;
  const KirinoMMTApplicationPermissionView *permissions;
  size_t permission_count;
  KirinoMMTApplicationEntryView entry;
} KirinoMMTApplicationView;

typedef struct {
  uint8_t region_number, left_top_pos_x, left_top_pos_y;
  uint8_t right_down_pos_x, right_down_pos_y, layer_order;
} KirinoMMTApplicationLayoutRegionView;

typedef struct {
  uint8_t layout_number, device_id;
  const KirinoMMTApplicationLayoutRegionView *regions;
  size_t region_count;
} KirinoMMTApplicationLayoutDeviceView;

typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  KirinoMMTContextView context;
  uint16_t source_packet;
  uint8_t wire_version;
  uint64_t route_generation, incarnation, completion_offset;
  const KirinoMMTApplicationLayoutDeviceView *devices;
  size_t device_count;
  bool has_background_color;
  uint32_t background_color_rgb;
} KirinoMMTApplicationLayoutView;

typedef struct {
  uint8_t tag;
  uint16_t packet;
} KirinoMMTApplicationEventRouteView;

typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  KirinoMMTContextView context;
  uint64_t route_generation, incarnation, completion_offset;
  uint16_t source_packet;
  uint8_t tag, wire_version;
} KirinoMMTApplicationSignalReceipt;

typedef struct {
  KirinoMMTApplicationSignalReceipt receipt;
  uint8_t data_event_id, message_id, message_version, time_mode, type;
  uint16_t group_id, raw_message_id;
  uint64_t time_value;
  KirinoStatus support_status;
  KirinoBytesView private_data;
} KirinoMMTApplicationEventView;

typedef struct {
  KirinoMMTApplicationSignalReceipt receipt;
  uint64_t utc, npt;
  uint8_t scale, leap_indicator;
  KirinoStatus support_status;
} KirinoMMTApplicationNPTReferenceView;

typedef struct {
  KirinoMMTApplicationSignalReceipt receipt;
  uint8_t data_event_id;
  uint16_t group_id;
} KirinoMMTViewerParticipationView;

typedef struct {
  KirinoMMTContextView context;
  uint64_t flow_generation;
  uint16_t ait_packet;
  bool dt_message_flag, has_dt_packet;
  uint16_t dt_packet;
  uint64_t dt_incarnation; /* Zero without a valid DT route. */
  /* Raw MPT value: 0 = 1920x1080, 1 = 3840x2160, 2 = 7680x4320. */
  uint8_t document_resolution;
  KirinoMMTApplicationEventRouteView event_routes[10];
  size_t event_route_count;
  uint64_t completion_offset;
} KirinoMMTApplicationRouteView;

typedef struct {
  uint64_t collector_id, request_revision;
  KirinoObservationID observation;
  KirinoServiceID service;
  uint64_t dt_incarnation, directory_incarnation;
  size_t directory_index;
} KirinoMMTApplicationResourceScope;

typedef struct {
  KirinoMMTApplicationResourceScope scope;
  KirinoBytesView base_directory;
} KirinoMMTApplicationDirectoryView;

typedef struct {
  KirinoMMTApplicationResourceScope scope;
  uint64_t file_incarnation;
} KirinoMMTApplicationResourceReceipt;

typedef struct {
  KirinoMMTApplicationResourceReceipt receipt;
  KirinoBytesView content_type, body;
} KirinoMMTApplicationResourceView;

typedef enum {
  KIRINO_MMT_APPLICATION_RESOURCE_PENDING,
  KIRINO_MMT_APPLICATION_RESOURCE_ABSENT,
  KIRINO_MMT_APPLICATION_RESOURCE_STALE,
  KIRINO_MMT_APPLICATION_RESOURCE_LIMITED,
  KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE
} KirinoMMTApplicationResourceStatus;

typedef struct {
  KirinoMMTApplicationResourceStatus status;
  KirinoMMTApplicationResource *resource; /* Owned when AVAILABLE. */
} KirinoMMTApplicationResourceResult;

typedef struct {
  KirinoServiceID service; /* The requested service; zero after detach. */
  bool has_route, has_ait;
  KirinoMMTApplicationRouteView route;
  KirinoMMTApplicationReceipt receipt;
  const KirinoMMTApplicationView *applications;
  size_t application_count;
  const KirinoMMTApplicationDirectoryView *directories;
  size_t directory_count;
  KirinoStatus resource_status; /* Resource acquisition limit or failure, independent of AIT. */
  const KirinoMMTApplicationLayoutView *layout;
} KirinoMMTApplicationStateView;

typedef enum {
  KIRINO_MMT_APPLICATION_ROUTE,
  KIRINO_MMT_APPLICATION_AIT,
  KIRINO_MMT_APPLICATION_DIRECTORY,
  KIRINO_MMT_APPLICATION_LAYOUT,
  KIRINO_MMT_APPLICATION_EVENT,
  KIRINO_MMT_APPLICATION_NPT_REFERENCE,
  KIRINO_MMT_APPLICATION_VIEWER_PARTICIPATION
} KirinoMMTApplicationChangeKind;

typedef struct {
  KirinoMMTApplicationChangeKind kind;
  uint64_t sequence;
  KirinoMMTApplicationStateView state;
  const KirinoMMTApplicationEventView *event;
  const KirinoMMTApplicationNPTReferenceView *npt_reference;
  const KirinoMMTViewerParticipationView *viewer;
  /* Async directory publications use a conservative input-completion bound. */
  uint64_t completion_offset;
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

/* Path is a UTF-8, query-free path relative to the scope's base directory.
 * A valid request returns OK and a resource status. Handles own their views
 * until release even when a later request with the same scope returns STALE. */
KirinoStatus kirino_mmt_application_data_resource(KirinoMMTApplicationData *,
                                                  const KirinoMMTApplicationResourceScope *,
                                                  const uint8_t *path, size_t path_size,
                                                  KirinoMMTApplicationResourceResult *);
bool kirino_mmt_application_data_is_resource_current(const KirinoMMTApplicationData *,
                                                     const KirinoMMTApplicationResourceReceipt *);
const KirinoMMTApplicationResourceView *
kirino_mmt_application_resource_view(const KirinoMMTApplicationResource *);
void kirino_mmt_application_resource_retain(KirinoMMTApplicationResource *);
void kirino_mmt_application_resource_release(KirinoMMTApplicationResource *);

/* One coalescible wake signal per collector. It can run on an input or
 * resource worker thread. The callback must only signal a reader and must
 * return without calling into this collector. Unregistering waits for any
 * callback in progress, after which its context may be freed. */
typedef void (*KirinoMMTApplicationWake)(void *context);
void kirino_mmt_application_data_set_wake(KirinoMMTApplicationData *, KirinoMMTApplicationWake,
                                          void *context);

#ifdef __cplusplus
}
#endif
#endif
