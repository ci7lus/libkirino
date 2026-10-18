// SPDX-License-Identifier: MPL-2.0
#include "ts_observer.hpp"
#include "si_internal.hpp"

namespace kirino {
TSObserver::TSObserver(KirinoAnalysis *a) : analysis(a) {
  if (!a || a->config.mode != KIRINO_ANALYSIS_CONTINUOUS)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  kirino_analysis_retain(a);
}

TSObserver::~TSObserver() { kirino_analysis_destroy(analysis); }

KirinoStatus TSObserver::observe(std::span<const uint8_t> bytes, uint64_t offset) {
  if (expected && *expected != offset) {
    auto status = seek(offset);
    if (status != KIRINO_OK)
      return status;
  }
  auto status = kirino_analysis_feed(analysis, bytes.data(), bytes.size(), offset);
  if (status == KIRINO_OK)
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
