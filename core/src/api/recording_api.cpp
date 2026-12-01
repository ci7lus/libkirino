// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
#include "timing/clock_map.hpp"
#include "timing/recording_origin.hpp"
#include <algorithm>

KirinoRecordingOrigin *kirino::analysis::TSState::recording_origin_publication() {
  if (!dvr_recording_origin)
    return recording_origin.publication();
  kirino_recording_origin_retain(dvr_recording_origin.get());
  return dvr_recording_origin.get();
}

bool kirino::analysis::TSState::update_dvr_recording_origin(const KirinoRecordingOrigin &origin) {
  if (dvr_recording_origin && dvr_origin_revision == origin.view.revision &&
      dvr_recording_origin->view.origin_identity == origin.view.origin_identity)
    return false;
  const auto revision =
      std::max(recording_origin.view().revision, recording_origin_view().revision);
  if (revision == UINT64_MAX)
    throw Limit{};
  auto copy = kirino::timing::copy_recording_origin(origin, budget, revision + 1);
  if (clocks)
    clocks->recording_origin_changed();
  dvr_recording_origin.reset(copy.release());
  dvr_origin_revision = origin.view.revision;
  return true;
}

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
    *out = a->ts() ? a->ts()->recording_origin_publication() : reducer(*a).publication();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_query_recording_origin(const KirinoAnalysis *a,
                                                    KirinoRecordingOriginView *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  *out = a->ts() ? a->ts()->recording_origin_view() : reducer(*a).view();
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_seed_recording_origin(KirinoAnalysis *a,
                                                   const KirinoRecordingOrigin *p) {
  if (!a || !p)
    return KIRINO_INVALID_DATA;
  if (auto *mmt = a->mmt()) {
    return kirino::api::boundary([&] { return mmt->seed_recording_origin(*p); });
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
