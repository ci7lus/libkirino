// SPDX-License-Identifier: MPL-2.0
#include "ts_observer.hpp"
#include "si_internal.hpp"

namespace kirino {
TSObserver::TSObserver(KirinoAnalysis *a, bool playback, bool shared_budget,
                       std::optional<KirinoServiceSelector> playback_selection)
    : analysis(a) {
  if (!a || !a->ts() || a->ts()->config.mode != KIRINO_ANALYSIS_CONTINUOUS)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  if (playback && a->ts()->program_authority)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  kirino_analysis_retain(a);
  try {
    if (playback) {
      KirinoAnalysisConfig config = shared_budget ? a->ts()->config : KirinoAnalysisConfig{};
      config.mode = KIRINO_ANALYSIS_CONTINUOUS;
      config.identity = a->ts()->identity;
      config.selection = a->ts()->config.selection;
      if (playback_selection) {
        config.selection = *playback_selection;
      }
      critical = std::make_unique<analysis::TSState>(config, a->ts());
      if (shared_budget)
        critical->budget = a->ts()->budget;
      critical->enable_program_history();
      for (auto &[key, table] : a->ts()->tables)
        if (key.id == 0 || key.id == 2)
          table.identities.emplace();
      a->ts()->program_authority = critical.get();
    }
    if (a->ts()->has_offset)
      expected = a->ts()->next_offset;
  } catch (...) {
    kirino_analysis_destroy(a);
    throw;
  }
}

TSObserver::~TSObserver() {
  if (critical)
    analysis->ts()->program_authority = nullptr;
  critical.reset();
  kirino_analysis_destroy(analysis);
}

KirinoStatus TSObserver::observe(std::span<const uint8_t> bytes, uint64_t offset) {
  if (expected && *expected != offset) {
    auto status = seek(offset);
    if (status != KIRINO_OK)
      return status;
  }
  auto status = kirino_analysis_feed(analysis, bytes.data(), bytes.size(), offset);
  expected = offset + bytes.size();
  return status;
}

KirinoStatus TSObserver::seek(uint64_t offset) {
  auto status = kirino_analysis_begin_epoch(analysis, offset, nullptr);
  if (status == KIRINO_OK)
    expected = offset;
  return status;
}
} // namespace kirino
