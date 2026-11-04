/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/analysis.h>
#include <kirino/input.h>
#include <kirino/timing.h>

int main(void) {
  KirinoMMTClockSourceView mmt_clock = {0};
  KirinoMMTMappingReceiptsView used_receipts = {0}, supporting_receipts = {0};
  mmt_clock.used_receipts = &used_receipts;
  mmt_clock.supporting_receipts = &supporting_receipts;
  mmt_clock.has_used_receipts = true;
  used_receipts.timestamp.range.begin = 10;
  supporting_receipts.extended_timestamp.table_version = 3;
  if (!mmt_clock.has_used_receipts || mmt_clock.used_receipts->timestamp.range.begin != 10 ||
      mmt_clock.supporting_receipts->extended_timestamp.table_version != 3)
    return 1;

  KirinoAnalysis *analysis = NULL;
  KirinoSISnapshot *snapshot = NULL;
  if (kirino_analysis_create(NULL, &analysis) != KIRINO_OK)
    return 1;
  if (kirino_analysis_feed(analysis, NULL, 1, 0) != KIRINO_INVALID_DATA)
    return 2;
  if (kirino_analysis_snapshot(analysis, KIRINO_SNAPSHOT_RAW, &snapshot) != KIRINO_OK)
    return 3;
  kirino_analysis_destroy(analysis);
  if (kirino_si_snapshot_view(snapshot)->inventory_state != KIRINO_SI_MISSING)
    return 4;
  kirino_si_snapshot_release(snapshot);
  KirinoAnalysisConfig config = {0};
  config.observe_clock = true;
  KirinoClockSnapshot *clock = NULL;
  if (kirino_analysis_create(&config, &analysis) != KIRINO_OK)
    return 5;
  if (kirino_analysis_clock_snapshot(analysis, &clock) != KIRINO_OK)
    return 6;
  kirino_analysis_destroy(analysis);
  const KirinoClockSnapshotView *view = kirino_clock_snapshot_view(clock);
  if (!view || !view->observation.source.value || view->point_count)
    return 7;
  kirino_clock_snapshot_retain(clock);
  kirino_clock_snapshot_release(clock);
  kirino_clock_snapshot_release(clock);
  return 0;
}
