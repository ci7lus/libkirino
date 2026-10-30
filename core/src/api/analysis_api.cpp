// SPDX-License-Identifier: MPL-2.0
#include "analysis/transport_capabilities.hpp"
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
  if (!a)
    return KIRINO_INVALID_DATA;
  return a->ts() ? a->ts()->feed(data, size, offset) : a->mmt()->feed(data, size, offset);
}

KirinoStatus kirino_analysis_query(const KirinoAnalysis *a, KirinoAcquisitionSummary *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  *out = a->ts() ? a->ts()->summary : a->mmt()->summary();
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_progress(const KirinoAnalysis *a, KirinoAnalysisProgress *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  if (a->mmt()) {
    *out = a->mmt()->progress();
    return KIRINO_OK;
  }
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

KirinoStatus kirino_analysis_transport_capabilities(const KirinoAnalysis *a,
                                                    KirinoTransportCapabilities *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  *out = kirino::analysis::transport_capabilities(a->mmt() ? KIRINO_TRANSPORT_MMT
                                                           : KIRINO_TRANSPORT_TS);
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_snapshot(KirinoAnalysis *a, uint32_t flags, KirinoSISnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!a || (flags & ~KIRINO_SNAPSHOT_RAW))
    return KIRINO_INVALID_DATA;
  if (a->mmt() && flags & KIRINO_SNAPSHOT_RAW)
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary([&] {
    *out = a->ts() ? a->ts()->snapshot(flags) : a->mmt()->snapshot();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_finish(KirinoAnalysis *a) {
  if (!a)
    return KIRINO_INVALID_DATA;
  return a->ts() ? a->ts()->finish() : a->mmt()->finish();
}

KirinoStatus kirino_analysis_begin_epoch(KirinoAnalysis *a, uint64_t offset,
                                         KirinoObservationID *out) {
  if (!a)
    return KIRINO_INVALID_DATA;
  if (a->mmt())
    return a->mmt()->begin_epoch(offset, out);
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
  return a ? (a->ts() ? a->ts()->identity : a->mmt()->identity()) : nullptr;
}

void kirino_analysis_destroy(KirinoAnalysis *a) {
  if (a && --a->references == 0)
    delete a;
}

const KirinoSISnapshotView *kirino_si_snapshot_view(const KirinoSISnapshot *s) {
  return s ? &s->view : nullptr;
}

const KirinoSIMMTEvidenceView *kirino_si_snapshot_mmt_evidence(const KirinoSISnapshot *s) {
  return s && s->mmt_projection ? &s->mmt_evidence : nullptr;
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
