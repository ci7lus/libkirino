// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
#include "timing/recording_origin.hpp"
extern "C" {
KirinoStatus kirino_analysis_recording_origin(KirinoAnalysis *a, KirinoRecordingOrigin **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!a)
    return KIRINO_INVALID_DATA;
  if (!a->ts())
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary([&] {
    *out = a->ts()->recording_origin.publication();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_query_recording_origin(const KirinoAnalysis *a,
                                                    KirinoRecordingOriginView *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  if (!a->ts())
    return KIRINO_UNSUPPORTED;
  *out = a->ts()->recording_origin.view();
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_seed_recording_origin(KirinoAnalysis *a,
                                                   const KirinoRecordingOrigin *p) {
  if (!a || !p)
    return KIRINO_INVALID_DATA;
  if (!a->ts())
    return KIRINO_UNSUPPORTED;
  if (a->ts()->has_offset)
    return KIRINO_INVALID_DATA;
  if (p->view.source.value != a->ts()->summary.observation.source.value)
    return KIRINO_SOURCE_CHANGED;
  if (a->ts()->config.service_id && p->view.ts_service_id != a->ts()->config.service_id)
    return KIRINO_INVALID_DATA;
  a->ts()->recording_origin.seed(*p);
  return KIRINO_OK;
}

const KirinoRecordingOriginView *kirino_recording_origin_view(const KirinoRecordingOrigin *p) {
  return p ? &p->view : nullptr;
}

void kirino_recording_origin_retain(KirinoRecordingOrigin *p) {
  if (p)
    ++p->references;
}

void kirino_recording_origin_release(KirinoRecordingOrigin *p) {
  if (p && --p->references == 0)
    delete p;
}
}
