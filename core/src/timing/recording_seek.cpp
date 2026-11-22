// SPDX-License-Identifier: MPL-2.0
#include "kirino/timing.h"
#include <cmath>
#include <optional>

namespace {
bool valid(KirinoTime time) { return time.valid && time.timescale > 0; }

double seconds(KirinoTime time) { return double(time.value) / time.timescale; }

double seconds_at_delta(KirinoTime time, KirinoTime delta, bool subtract) {
  const __int128 base = __int128(time.value) * delta.timescale;
  const __int128 change = __int128(delta.value) * time.timescale;
  return double(subtract ? base - change : base + change) /
         double(int64_t(time.timescale) * delta.timescale);
}

struct SeekModel {
  double bytes_per_second;
  double duration_seconds;
  double anchor_elapsed;
  int64_t anchor_offset;
};

std::optional<SeekModel> model(const KirinoRecordingSeekEvidence &evidence) {
  if (!evidence.byte_length || evidence.byte_length > uint64_t(INT64_MAX))
    return std::nullopt;
  if (!evidence.timeline_discontinuous && evidence.byte_delta && evidence.interval_us &&
      evidence.anchor_offset >= 0 && valid(evidence.anchor_pts) && valid(evidence.origin)) {
    const auto rate = double(evidence.byte_delta) / double(evidence.interval_us) * 1000000;
    const auto elapsed = seconds_at_delta(evidence.anchor_pts, evidence.origin, true);
    return SeekModel{rate, 0, elapsed, evidence.anchor_offset};
  }
  if (valid(evidence.duration) && evidence.duration.value > 0 &&
      (evidence.duration_confidence == KIRINO_DURATION_ESTIMATED ||
       evidence.duration_confidence == KIRINO_DURATION_CONFIRMED)) {
    const auto duration = seconds(evidence.duration);
    return SeekModel{double(evidence.byte_length) / duration, duration, 0, 0};
  }
  return std::nullopt;
}

std::optional<uint64_t> offset(const SeekModel &model, double elapsed, uint64_t length, bool seek) {
  double position;
  if (!model.duration_seconds)
    position =
        double(model.anchor_offset) + (elapsed - model.anchor_elapsed) * model.bytes_per_second;
  else if (seek)
    position = elapsed / model.duration_seconds * double(length);
  else
    position = elapsed * model.bytes_per_second;
  if (!std::isfinite(position))
    return std::nullopt;
  if ((seek && elapsed == 0) || position <= 0)
    return 0;
  if (position >= double(length - 1))
    return length - 1;
  return uint64_t(position);
}
} // namespace

extern "C" bool kirino_recording_seek_available(const KirinoRecordingSeekEvidence *evidence) {
  return evidence && model(*evidence).has_value();
}

extern "C" KirinoStatus kirino_recording_seek_plan(const KirinoRecordingSeekEvidence *evidence,
                                                   KirinoTime elapsed, const KirinoTime *backoff,
                                                   KirinoRecordingSeekPlan *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!evidence || !valid(elapsed) || elapsed.value < 0 || elapsed.epoch != 0 ||
      (backoff && !valid(*backoff)))
    return KIRINO_INVALID_DATA;
  const auto estimate = model(*evidence);
  if (!estimate)
    return KIRINO_UNSUPPORTED;
  const auto duration = evidence->duration;
  if (valid(duration) && duration.value > 0 &&
      __int128(elapsed.value) * duration.timescale >= __int128(duration.value) * elapsed.timescale)
    return KIRINO_INVALID_DATA;

  auto early = backoff ? seconds_at_delta(elapsed, *backoff, true) : seconds(elapsed);
  if (early < 0)
    early = 0;
  const auto start = offset(*estimate, early, evidence->byte_length, true);
  if (!start)
    return KIRINO_INVALID_DATA;
  if (backoff) {
    const auto late =
        offset(*estimate, seconds_at_delta(elapsed, *backoff, false), evidence->byte_length, true);
    if (!late)
      return KIRINO_INVALID_DATA;
    if (*late > *start)
      out->read_allowance = *late - *start;
  }
  out->offset = *start;
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_recording_seek_estimate(const KirinoRecordingSeekEvidence *evidence,
                                                       double elapsed_seconds,
                                                       KirinoRecordingByteEstimate *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!evidence || !std::isfinite(elapsed_seconds) || elapsed_seconds < 0)
    return KIRINO_INVALID_DATA;
  const auto estimate = model(*evidence);
  if (!estimate)
    return KIRINO_UNSUPPORTED;
  const auto point = offset(*estimate, elapsed_seconds, evidence->byte_length, false);
  if (!point)
    return KIRINO_INVALID_DATA;
  *out = {*point, estimate->bytes_per_second};
  return KIRINO_OK;
}
