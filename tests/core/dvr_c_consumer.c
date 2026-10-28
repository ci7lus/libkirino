/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <kirino/dvr.h>

int main(void) {
  KirinoDVRLimits limits = {0};
  limits.max_total_bytes = 65536;
  limits.max_snapshot_bytes = 4096;
  limits.max_future_bytes = 188 * 64;
  KirinoDVR *dvr = 0;
  assert(kirino_dvr_create(0, &limits, &dvr, NULL) == KIRINO_OK);
  KirinoDVRSnapshot *snapshot = 0;
  assert(kirino_dvr_snapshot(dvr, &snapshot, NULL) == KIRINO_OK);
  const KirinoDVRSnapshotView *view = kirino_dvr_snapshot_view(snapshot);
  assert(!view->history_enabled && view->range_count == 0);
  KirinoDVRPlaybackSelection selection = {0};
  KirinoDVREdgeResult edge = {0};
  assert(kirino_dvr_live_edge(dvr, &selection, &edge, NULL) == KIRINO_OK);
  assert(edge.reason == KIRINO_DVR_DISABLED);
  kirino_dvr_cancel(dvr);
  kirino_dvr_release(dvr);
  assert(kirino_dvr_snapshot_view(snapshot)->reason == KIRINO_DVR_DISABLED);
  kirino_dvr_snapshot_release(snapshot);
  return 0;
}
