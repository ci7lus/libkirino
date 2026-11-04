// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
#include "timing/recording_origin.hpp"

namespace {
kirino::timing::RecordingOriginState &reducer(KirinoAnalysis &a) {
  return a.ts() ? a.ts()->recording_origin : a.mmt()->recording_origin();
}

const kirino::timing::RecordingOriginState &reducer(const KirinoAnalysis &a) {
  return a.ts() ? a.ts()->recording_origin : a.mmt()->recording_origin();
}
} // namespace

extern "C" {
KirinoStatus kirino_analysis_recording_origin(KirinoAnalysis *a, KirinoRecordingOrigin **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!a)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = reducer(*a).publication();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_query_recording_origin(const KirinoAnalysis *a,
                                                    KirinoRecordingOriginView *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  *out = reducer(*a).view();
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_seed_recording_origin(KirinoAnalysis *a,
                                                   const KirinoRecordingOrigin *p) {
  if (!a || !p)
    return KIRINO_INVALID_DATA;
  if (auto *mmt = a->mmt()) {
    if (p->view.transport.kind != KIRINO_TRANSPORT_MMT)
      return KIRINO_UNSUPPORTED;
    if (mmt->has_offset())
      return KIRINO_INVALID_DATA;
    if (p->view.source.value != mmt->summary().observation.source.value)
      return KIRINO_SOURCE_CHANGED;
    mmt->recording_origin().seed(*p);
    return KIRINO_OK;
  }
  if (p->view.transport.kind != KIRINO_TRANSPORT_TS)
    return KIRINO_UNSUPPORTED;
  if (a->ts()->has_offset)
    return KIRINO_INVALID_DATA;
  if (p->view.source.value != a->ts()->summary.observation.source.value)
    return KIRINO_SOURCE_CHANGED;
  if (a->ts()->selected_sid && p->view.transport.value.ts.service_id != a->ts()->selected_sid)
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
