// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "commercial/detector.hpp"
#include "commercial/probe.hpp"
#include <cmath>
#include <memory>
using kirino::api::boundary;

struct KirinoCommercialDetector {
  kirino::commercial::Detector detector;
};

extern "C" {
KirinoStatus kirino_commercial_detector_create(KirinoCommercialDetector **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return boundary([&] {
    *out = std::make_unique<KirinoCommercialDetector>().release();
    return KIRINO_OK;
  });
}

void kirino_commercial_detector_release(KirinoCommercialDetector *d) { delete d; }

void kirino_commercial_detector_reset(KirinoCommercialDetector *d) {
  if (d)
    d->detector.reset();
}

void kirino_commercial_detector_begin_range(KirinoCommercialDetector *d) {
  if (d)
    d->detector.begin_range();
}

void kirino_commercial_detector_feed_audio(KirinoCommercialDetector *d,
                                           const KirinoFrameView *frame) {
  if (!d || !frame)
    return;
  try {
    d->detector.feed_audio(*frame);
  } catch (...) {
  }
}

size_t kirino_commercial_detector_anchors(const KirinoCommercialDetector *d, int64_t position_us,
                                          int64_t *out, size_t capacity) {
  if (!d || !out)
    return 0;
  return d->detector.anchors(position_us, out, capacity);
}

void kirino_commercial_detector_configure_notifications(KirinoCommercialDetector *d, bool enabled,
                                                        uint64_t generation) {
  if (d)
    d->detector.configure_notifications(enabled, generation);
}

void kirino_commercial_detector_require_scope(KirinoCommercialDetector *d,
                                              KirinoCommercialScope scope) {
  if (d)
    d->detector.require_scope(scope);
}

void kirino_commercial_detector_feed_audio_scoped(KirinoCommercialDetector *d,
                                                  const KirinoFrameView *frame,
                                                  KirinoCommercialScope scope) {
  if (!d || !frame)
    return;
  try {
    d->detector.feed_audio(*frame, scope);
  } catch (...) {
    d->detector.begin_range();
  }
}

size_t kirino_commercial_detector_take_breaks(KirinoCommercialDetector *d, int64_t position,
                                              KirinoCommercialScope scope,
                                              KirinoCommercialBreak *out, size_t capacity) {
  if (!d || !out)
    return 0;
  return d->detector.take_breaks(position, scope, out, capacity);
}

KirinoStatus kirino_commercial_walk(const KirinoCommercialWalkRequest *request,
                                    const KirinoCommercialReader *reader,
                                    KirinoCommercialWalkResult *result) {
  if (!request || !reader || !reader->read || !result)
    return KIRINO_INVALID_DATA;
  *result = {};
  if (request->probe_window_ms < 1500 || request->probe_window_ms > 4000 ||
      (request->search_effort != KIRINO_COMMERCIAL_SEARCH_ECONOMICAL &&
       request->search_effort != KIRINO_COMMERCIAL_SEARCH_THOROUGH))
    return KIRINO_UNSUPPORTED;
  if ((!request->anchors_us && request->anchor_count) || request->source_length == 0 ||
      !std::isfinite(request->bytes_per_second) || request->bytes_per_second <= 0 ||
      request->bytes_per_second > 1e12)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    kirino::commercial::run_walk(*request, *reader, *result);
    return KIRINO_OK;
  });
}
}
