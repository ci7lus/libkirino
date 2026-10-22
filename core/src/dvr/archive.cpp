// SPDX-License-Identifier: MPL-2.0
#include "archive.hpp"

namespace kirino::dvr {
static size_t history_capacity(const KirinoDVRLimits &limits) {
  if ((limits.max_past_bytes && limits.max_past_bytes < 188) ||
      (limits.max_future_bytes && limits.max_future_bytes < 188) ||
      limits.max_past_bytes > SIZE_MAX - limits.max_future_bytes || !limits.max_total_bytes ||
      limits.max_total_bytes > SIZE_MAX)
    throw api::Error{KIRINO_INVALID_DATA};
  if (!limits.max_past_bytes)
    return 0;
  auto bytes = limits.max_past_bytes / 188 * 188 + limits.max_future_bytes / 188 * 188;
  if (bytes > limits.max_total_bytes)
    throw api::Error{KIRINO_INVALID_DATA};
  return size_t(bytes);
}
} // namespace kirino::dvr

KirinoDVR::KirinoDVR(KirinoSourceIdentity *source, KirinoDVRLimits l)
    : limits(l), budget(std::make_shared<kirino::dvr::Budget>(size_t(l.max_total_bytes))) {
  auto capacity = kirino::dvr::history_capacity(l);
  if (capacity) {
    control = budget->reserve(sizeof(KirinoDVR) + sizeof(kirino::transport::TSFramer));
    store = std::make_unique<kirino::dvr::BytePageRing>(capacity, budget);
    framer = std::make_unique<kirino::transport::TSFramer>();
  } else {
    reason = KIRINO_DVR_DISABLED;
  }
  if (source) {
    kirino_source_identity_retain(source);
    identity = source;
  } else {
    auto status = kirino_source_identity_create(&identity);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
  }
}

KirinoDVR::~KirinoDVR() { kirino_source_identity_release(identity); }

void KirinoDVR::packet(std::span<const uint8_t> bytes, uint64_t, size_t) {
  store->append(bytes, store->end());
  reason = KIRINO_DVR_AVAILABLE;
}

void KirinoDVR::gap(uint64_t) { reason = KIRINO_DVR_TIMELINE_BOUNDARY; }
