// SPDX-License-Identifier: MPL-2.0
#include "kirino/timing.h"

extern "C" KirinoRecordingTimeInfo
kirino_recording_time_select_measurement(KirinoRecordingTimeInfo *retained,
                                         KirinoRecordingTimeInfo current, bool source_consistent) {
  if (!retained)
    return current;
  if (!source_consistent || retained->source.value != current.source.value ||
      current.reason == KIRINO_TIME_SOURCE_CHANGED ||
      (current.media_timeline_discontinuous && retained->confidence == KIRINO_DURATION_ESTIMATED))
    *retained = {};
  if (source_consistent && current.duration.valid && current.reason != KIRINO_TIME_SOURCE_CHANGED &&
      (!retained->duration.valid || current.confidence >= retained->confidence))
    *retained = current;
  if (!retained->duration.valid || retained->confidence < current.confidence)
    return current;

  auto selected = *retained;
  selected.media_timeline_discontinuous = current.media_timeline_discontinuous;
  selected.time_seek_supported = current.time_seek_supported;
  selected.known_seek_range &= current.time_seek_supported;
  return selected;
}

extern "C" KirinoRecordingTimeInfo
kirino_recording_time_continue_measurement(KirinoRecordingTimeInfo retained,
                                           bool time_seek_supported) {
  retained.media_timeline_discontinuous = false;
  retained.time_seek_supported = time_seek_supported;
  retained.known_seek_range &= time_seek_supported;
  return retained;
}
