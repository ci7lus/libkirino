// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "input/input_internal.hpp"
#include "si/si_internal.hpp"
#include <kirino/analysis_runner.h>

namespace kirino::analysis {
constexpr uint32_t media_information =
    KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS | KIRINO_INFO_DURATION;

// Explicit optional capability supplied only by kirino_core. No registration or
// media symbol is referenced by the SI implementation.
struct MediaInspector {
  void *context = nullptr;
  KirinoStatus (*step)(void *, KirinoInput *, KirinoAnalysis *,
                       const KirinoAnalysisRequest *) = nullptr;
  void (*query)(const void *, KirinoAnalysisRunState *) = nullptr;
  KirinoStatus (*snapshot)(void *, KirinoMediaCatalog **) = nullptr;
  // Decode and display as far as the inspected headers establish them.
  void (*capabilities)(const void *, KirinoTransportCapabilities *) = nullptr;
  void (*destroy)(void *) = nullptr;
};

KirinoStatus create_run(const KirinoSource *, const KirinoAnalysisRequest *, MediaInspector,
                        KirinoAnalysisRun **);
} // namespace kirino::analysis
