/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MMT_APPLICATION_PRESENTATION_H
#define KIRINO_MMT_APPLICATION_PRESENTATION_H
#include "mmt_application_data.h"
#include "timing.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoMMTApplicationSnapshot KirinoMMTApplicationSnapshot;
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
#ifdef __cplusplus
}
#endif
#endif
