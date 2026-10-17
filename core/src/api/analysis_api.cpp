// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
#include <algorithm>
#include <limits>
#include <new>

namespace {
template <class F> KirinoStatus boundary(KirinoAnalysis *a, F &&run) noexcept {
  try {
    return run();
  } catch (const kirino::analysis::Limit &) {
    if (a) {
      a->terminal = KIRINO_LIMIT;
      a->finished = true;
      a->framing.clear();
      a->assembler.reset();
    }
    return KIRINO_LIMIT;
  } catch (const std::bad_alloc &) {
    if (a) {
      a->terminal = KIRINO_NO_MEMORY;
      a->finished = true;
    }
    return KIRINO_NO_MEMORY;
  } catch (...) {
    if (a) {
      a->terminal = KIRINO_INVALID_DATA;
      a->finished = true;
    }
    return KIRINO_INVALID_DATA;
  }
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

KirinoStatus kirino_analysis_snapshot(KirinoAnalysis *a, KirinoSISnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!a)
    return KIRINO_INVALID_DATA;
  return boundary(nullptr, [&] {
    *out = a->snapshot();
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
