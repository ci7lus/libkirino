/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MMT_APPLICATION_PRESENTATION_H
#define KIRINO_MMT_APPLICATION_PRESENTATION_H
#include "mmt_application_data.h"
#include "timing.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoMMTApplicationSnapshot KirinoMMTApplicationSnapshot;
typedef struct KirinoMMTApplicationProjection KirinoMMTApplicationProjection;

typedef struct {
  KirinoMMTApplicationChangeView change;
  KirinoTime activation_utc_upper;
} KirinoMMTApplicationProjectedChangeView;

typedef struct {
  KirinoProjectionState state;
  KirinoProjectionReason reason;
  KirinoObservationID observation;
  KirinoServiceID service;
  uint64_t native_epoch, presentation_epoch, source_offset, state_sequence, evicted_through;
  uint64_t receiver_sequence;
  KirinoTime presented, utc_lower, utc_upper;
  KirinoMMTApplicationStateView application;
  const KirinoMMTApplicationProjectedChangeView *changes;
  size_t change_count;
  KirinoProjectionState layout_state;
  const KirinoMMTApplicationLayoutDeviceView *device;
  const KirinoMMTApplicationLayoutRegionView *region;
} KirinoMMTApplicationProjectionView;

typedef struct {
  KirinoProjectionState state;
  KirinoProjectionReason reason;
  KirinoStatus support_status;
  KirinoTime target_utc_upper;
  bool due;
} KirinoMMTApplicationEventTimingView;

/* Pins versioned reception history without copying resource bodies. Resource
 * arrival within a pinned version may complete after snapshot creation. A new
 * directory never replaces the pinned version. Call concurrently with feed. */
KirinoStatus kirino_mmt_application_data_snapshot(KirinoMMTApplicationData *,
                                                  KirinoMMTApplicationSnapshot **);
void kirino_mmt_application_snapshot_retain(KirinoMMTApplicationSnapshot *);
void kirino_mmt_application_snapshot_release(KirinoMMTApplicationSnapshot *);
/* Reads the exact directory version pinned by this snapshot, including after
 * collector detach. A missing version returns STALE. Available handles own
 * immutable MIME and body bytes until release. */
KirinoStatus kirino_mmt_application_snapshot_resource(const KirinoMMTApplicationSnapshot *,
                                                      const KirinoMMTApplicationResourceScope *,
                                                      const uint8_t *, size_t,
                                                      KirinoMMTApplicationResourceResult *);
/* stamp requires an owned MMT media proof. Reception position alone cannot
 * make state eligible. Unknown clocks and gaps do not become empty success. */
KirinoStatus kirino_mmt_application_project(const KirinoMMTApplicationSnapshot *,
                                            const KirinoClockPublication *, KirinoServiceID,
                                            KirinoClockStamp, KirinoMMTApplicationProjection **);
const KirinoMMTApplicationProjectionView *
kirino_mmt_application_projection_view(const KirinoMMTApplicationProjection *);
void kirino_mmt_application_projection_retain(KirinoMMTApplicationProjection *);
void kirino_mmt_application_projection_release(KirinoMMTApplicationProjection *);
KirinoStatus kirino_mmt_application_projection_resource(const KirinoMMTApplicationProjection *,
                                                        const KirinoMMTApplicationResourceScope *,
                                                        const uint8_t *, size_t,
                                                        KirinoMMTApplicationResourceResult *);
bool kirino_mmt_application_projection_is_resource_current(
    const KirinoMMTApplicationProjection *, const KirinoMMTApplicationResourceReceipt *);
/* The caller selects at most one NPT reference tag. A different general-event
 * tag is expected. No reference is required for immediate events. */
KirinoStatus kirino_mmt_application_event_timing(const KirinoMMTApplicationProjection *,
                                                 const KirinoMMTApplicationSignalReceipt *,
                                                 bool has_reference, uint8_t reference_tag,
                                                 KirinoMMTApplicationEventTimingView *);
/* Maps a raw NPT using the reference valid at this presentation. A caller
 * retaining an already accepted event must separately preserve its receipt,
 * route and activation bound; this does not authenticate a new event. */
KirinoStatus kirino_mmt_application_npt_time(const KirinoMMTApplicationProjection *,
                                             uint8_t reference_tag, uint64_t npt,
                                             KirinoMMTApplicationEventTimingView *);
#ifdef __cplusplus
}
#endif
#endif
