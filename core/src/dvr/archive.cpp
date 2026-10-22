// SPDX-License-Identifier: MPL-2.0
#include "archive.hpp"
#include "api/monotonic_id.hpp"
#include "transport_index.hpp"
#include <algorithm>

namespace {
std::atomic<uint64_t> next_dvr_id{1};
}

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
  if (!kirino::api::allocate_monotonic(next_dvr_id, id))
    throw kirino::api::Error{KIRINO_LIMIT};
  auto capacity = kirino::dvr::history_capacity(l);
  snapshots = std::make_shared<kirino::dvr::Budget>(size_t(l.max_snapshot_bytes));
  readers = std::make_shared<kirino::dvr::Budget>(size_t(l.max_reader_bytes));
  export_pins = std::make_shared<kirino::dvr::Budget>(size_t(l.max_export_pin_bytes));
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
  try {
    if (capacity)
      index = std::make_unique<kirino::dvr::TransportIndex>(identity, id, l, budget);
  } catch (...) {
    kirino_source_identity_release(identity);
    throw;
  }
}

KirinoDVR::~KirinoDVR() { kirino_source_identity_release(identity); }

void KirinoDVR::packet(std::span<const uint8_t> bytes, uint64_t raw, size_t stride) {
  auto offset = received_end;
  if (received_end > UINT64_MAX - bytes.size())
    throw kirino::api::Error{KIRINO_LIMIT};
  received_end += bytes.size();
  if (window.state == KIRINO_DVR_SEALED)
    return;
  if (window.state == KIRINO_DVR_ACTIVE && offset >= window.limit_offset) {
    seal_future();
    return;
  }
  store->append(bytes, offset);
  index->observe(bytes, offset, raw, stride, store->begin());
  reason = KIRINO_DVR_AVAILABLE;
  if (window.state == KIRINO_DVR_ACTIVE) {
    window.accepted_end = store->end();
    window.playable_end = index->playable_end(read_begin(), read_end());
    if (window.accepted_end >= window.limit_offset)
      seal_future();
  }
}

void KirinoDVR::gap(uint64_t) {
  reason = KIRINO_DVR_TIMELINE_BOUNDARY;
  if (index)
    index->gap(store->end());
}

uint64_t KirinoDVR::read_begin() const {
  if (!store)
    return 0;
  return window.state == KIRINO_DVR_ROLLING ? store->begin()
                                            : std::max(store->begin(), window.begin_offset);
}

uint64_t KirinoDVR::read_end() const {
  if (!store)
    return 0;
  return window.state == KIRINO_DVR_ROLLING ? store->end()
                                            : std::min(store->end(), window.limit_offset);
}

void KirinoDVR::seal_future() {
  window.state = KIRINO_DVR_SEALED;
  window.reason = KIRINO_DVR_FUTURE_LIMIT;
  window.accepted_end = read_end();
  window.playable_end = index->playable_end(read_begin(), read_end());
  reason = KIRINO_DVR_FUTURE_LIMIT;
  changed.notify_all();
}
