// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
#include <algorithm>
#include <limits>
#include <new>

namespace {
template <class F> KirinoStatus boundary(KirinoAnalysis *a, F &&run) noexcept {
  return kirino::api::boundary(static_cast<F &&>(run), [a](KirinoStatus status) noexcept {
    if (!a)
      return;
    a->terminal = status;
    a->finished = true;
    if (status == KIRINO_LIMIT) {
      a->framing.clear();
      a->assembler.reset();
      a->partial_kinds.clear();
    }
    a->refresh_state();
  });
}
} // namespace

extern "C" {
KirinoStatus kirino_analysis_create(const KirinoAnalysisConfig *config, KirinoAnalysis **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return boundary(nullptr, [&] {
    *out = new KirinoAnalysis(config ? *config : KirinoAnalysisConfig{});
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_feed(KirinoAnalysis *a, const uint8_t *data, size_t size,
                                  uint64_t offset) {
  if (!a)
    return KIRINO_INVALID_DATA;
  if (a->finished)
    return a->terminal == KIRINO_OK ? KIRINO_END : a->terminal;
  if ((!data && size) || size > std::numeric_limits<uint64_t>::max() - offset)
    return KIRINO_INVALID_DATA;
  if (!size)
    return KIRINO_OK;
  if (a->has_offset && a->next_offset != offset)
    return KIRINO_INVALID_DATA;
  return boundary(a, [&] {
    if (!a->has_offset) {
      a->has_offset = true;
      a->front_offset = offset;
      a->next_offset = offset;
    }
    for (size_t n = 0; n < size;) {
      if (a->input_bytes == a->config.max_input_bytes)
        throw kirino::analysis::Limit{};
      auto retained = a->retained_bytes();
      if (retained >= a->config.max_bytes)
        throw kirino::analysis::Limit{};
      size_t target = a->stride ? 188 : 409;
      size_t count = std::min({size - n, target - a->framing.size(), a->config.max_bytes - retained,
                               size_t(std::min<uint64_t>(a->config.max_input_bytes - a->input_bytes,
                                                         std::numeric_limits<size_t>::max()))});
      for (size_t i = 0; i < count; ++i)
        a->framing.push_back(data[n + i]);
      a->input_bytes += count;
      a->next_offset += count;
      n += count;
      a->pump();
      a->enforce_limits();
    }
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_query(const KirinoAnalysis *a, KirinoAcquisitionSummary *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  *out = a->summary;
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_progress(const KirinoAnalysis *a, KirinoAnalysisProgress *out) {
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  auto usage = a->budget->usage();
  *out = {a->summary.observation, a->input_bytes,  a->next_offset,    a->sequence,
          a->invalid_sections,    a->clock_offset, a->clock_sequence, a->retained_bytes(),
          usage.parsed,           usage.storage,   usage.handles};
  return KIRINO_OK;
}

KirinoStatus kirino_analysis_snapshot(KirinoAnalysis *a, uint32_t flags, KirinoSISnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!a || (flags & ~KIRINO_SNAPSHOT_RAW))
    return KIRINO_INVALID_DATA;
  return boundary(nullptr, [&] {
    *out = a->snapshot(flags);
    return KIRINO_OK;
  });
}

KirinoStatus kirino_analysis_finish(KirinoAnalysis *a) {
  if (!a)
    return KIRINO_INVALID_DATA;
  if (a->finished)
    return a->terminal;
  return boundary(a, [&] {
    a->pump(true);
    a->framing.clear();
    a->finished = true;
    a->refresh_state();
    return KIRINO_OK;
  });
}

void kirino_analysis_destroy(KirinoAnalysis *a) { delete a; }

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
