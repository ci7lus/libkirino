/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/analysis.h>
#include <kirino/input.h>

int main(void) {
  KirinoAnalysis *analysis = NULL;
  KirinoSISnapshot *snapshot = NULL;
  if (kirino_analysis_create(NULL, &analysis) != KIRINO_OK)
    return 1;
  if (kirino_analysis_feed(analysis, NULL, 1, 0) != KIRINO_INVALID_DATA)
    return 2;
  if (kirino_analysis_snapshot(analysis, KIRINO_SNAPSHOT_RAW, &snapshot) != KIRINO_OK)
    return 3;
  kirino_analysis_destroy(analysis);
  if (kirino_si_snapshot_view(snapshot)->pat_state != KIRINO_SI_MISSING)
    return 4;
  kirino_si_snapshot_release(snapshot);
  return 0;
}
