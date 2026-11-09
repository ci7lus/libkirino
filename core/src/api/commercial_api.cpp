// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "commercial/detector.hpp"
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
}
