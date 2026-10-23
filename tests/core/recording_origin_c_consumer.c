/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/recording.h>

int main(void) {
  KirinoAnalysis *analysis = NULL;
  KirinoRecordingOrigin *origin = NULL;
  KirinoRecordingOriginView view = {0};
  if (kirino_analysis_create(NULL, &analysis) != KIRINO_OK)
    return 1;
  if (kirino_analysis_query_recording_origin(analysis, &view) != KIRINO_OK ||
      view.estimated_utc.valid)
    return 2;
  if (kirino_analysis_recording_origin(analysis, &origin) != KIRINO_OK)
    return 3;
  kirino_analysis_destroy(analysis);
  if (!kirino_recording_origin_view(origin)->source.value)
    return 4;
  kirino_recording_origin_release(origin);
  return 0;
}
