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
  return kirino::api::boundary([&] {
    if (a->ts()) {
      *out = a->ts()->recording_origin.publication();
      return KIRINO_OK;
    }
    auto reservation = std::make_unique<kirino::analysis::Reservation>(
        a->budget(), kirino::analysis::Usage{0, 0, sizeof(KirinoRecordingOrigin) + 256, 1});
    auto value = std::make_unique<KirinoRecordingOrigin>();
    value->reservation = std::move(reservation);
    const auto status = kirino_analysis_query_recording_origin(a, &value->view);
    if (status != KIRINO_OK)
      return status;
    *out = value.release();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_query_recording_origin(const KirinoAnalysis *a,
                                                    KirinoRecordingOriginView *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  if (!a->ts()) {
    *out = {};
    out->source = a->mmt()->summary().observation.source;
    out->state = KIRINO_RECORDING_ORIGIN_PENDING;
    out->reason = KIRINO_RECORDING_REASON_HEAD_MISSING;
    return KIRINO_OK;
  }
  *out = a->ts()->recording_origin.view();
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_seed_recording_origin(KirinoAnalysis *a,
                                                   const KirinoRecordingOrigin *p) {
  if (!a || !p)
    return KIRINO_INVALID_DATA;
  if (!a->ts())
    return KIRINO_UNSUPPORTED;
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
