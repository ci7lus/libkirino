// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
extern "C" {
KirinoStatus kirino_analysis_create(const KirinoAnalysisConfig *config, KirinoAnalysis **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    *out = new KirinoAnalysis(config ? *config : KirinoAnalysisConfig{});
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_feed(KirinoAnalysis *a, const uint8_t *data, size_t size,
                                  uint64_t offset) {
  return a ? a->ts()->feed(data, size, offset) : KIRINO_INVALID_DATA;
}

KirinoStatus kirino_analysis_query(const KirinoAnalysis *a, KirinoAcquisitionSummary *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  *out = a->ts()->summary;
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_progress(const KirinoAnalysis *a, KirinoAnalysisProgress *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  const auto &state = *a->ts();
  auto usage = state.budget->usage();
  *out = {state.summary.observation,
          state.input_bytes,
          state.next_offset,
          state.sequence,
          state.invalid_sections,
          state.clock_offset,
          state.clock_sequence,
          state.retained_bytes(),
          usage.parsed,
          usage.storage,
          usage.handles,
          state.discarded_input_bytes,
          state.evicted_sections};
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_snapshot(KirinoAnalysis *a, uint32_t flags, KirinoSISnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!a || (flags & ~KIRINO_SNAPSHOT_RAW))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = a->ts()->snapshot(flags);
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_finish(KirinoAnalysis *a) {
  return a ? a->ts()->finish() : KIRINO_INVALID_DATA;
}

KirinoStatus kirino_analysis_begin_epoch(KirinoAnalysis *a, uint64_t offset,
                                         KirinoObservationID *out) {
  if (!a)
    return KIRINO_INVALID_DATA;
  if (a->ts()->config.mode != KIRINO_ANALYSIS_CONTINUOUS)
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary([&] {
    a->ts()->begin_epoch(offset, out);
    return KIRINO_OK;
  });
}

void kirino_analysis_retain(KirinoAnalysis *a) {
  if (a)
    ++a->references;
}

KirinoSourceIdentity *kirino_analysis_identity(const KirinoAnalysis *a) {
  return a ? a->ts()->identity : nullptr;
}

void kirino_analysis_destroy(KirinoAnalysis *a) {
  if (a && --a->references == 0)
    delete a;
}

const KirinoSISnapshotView *kirino_si_snapshot_view(const KirinoSISnapshot *s) {
  return s ? &s->view : nullptr;
}

void kirino_si_snapshot_retain(KirinoSISnapshot *s) {
  if (s)
    ++s->references;
}

void kirino_si_snapshot_release(KirinoSISnapshot *s) {
  if (s && --s->references == 0)
    delete s;
}
}
