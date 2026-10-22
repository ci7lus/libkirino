// SPDX-License-Identifier: MPL-2.0
#include "archive.hpp"
#include "api/monotonic_id.hpp"
#include "input/input_internal.hpp"
#include "recording_job.hpp"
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
    if (capacity) {
      auto status = kirino::next_acquisition(*identity, normalization_observation);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
    }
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
  for (auto &[id, job] : jobs) {
    (void)id;
    if (job->recording && !job->cancelled)
      job->recording->append(bytes, offset);
  }
  if (!store)
    return;
  if (window.state == KIRINO_DVR_SEALED)
    return;
  if (window.state == KIRINO_DVR_ACTIVE && offset >= window.limit_offset) {
    seal_future();
    return;
  }
  try {
    store->append(bytes, offset);
    index->observe(bytes, offset, raw, stride, store->begin());
  } catch (const kirino::api::Error &error) {
    seal_history(error.status == KIRINO_LIMIT ? KIRINO_DVR_LIMIT : KIRINO_DVR_INPUT_FAILED, offset);
    return;
  } catch (const std::bad_alloc &) {
    seal_history(KIRINO_DVR_LIMIT, offset);
    return;
  }
  reason = KIRINO_DVR_AVAILABLE;
  if (window.state == KIRINO_DVR_ACTIVE) {
    window.accepted_end = store->end();
    window.playable_end = index->playable_end(read_begin(), read_end());
    if (window.accepted_end >= window.limit_offset)
      seal_future();
  }
}

void KirinoDVR::gap(uint64_t) {
  if (index && window.state != KIRINO_DVR_SEALED) {
    reason = KIRINO_DVR_TIMELINE_BOUNDARY;
    try {
      index->gap(store->end());
    } catch (const kirino::api::Error &) {
      seal_history(KIRINO_DVR_LIMIT, store->end());
    }
  }
  for (auto &[id, job] : jobs) {
    (void)id;
    if (job->recording)
      job->recording->gap();
  }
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

void KirinoDVR::seal_history(KirinoDVRReason why, uint64_t end) {
  auto begin = read_begin();
  window.state = KIRINO_DVR_SEALED;
  window.reason = why;
  window.begin_offset = begin;
  window.limit_offset = end;
  window.accepted_end = read_end();
  window.playable_end = index->playable_end(read_begin(), read_end());
  reason = why;
  changed.notify_all();
}

KirinoStatus KirinoDVR::clear(bool preserve_reception) {
  if (!store)
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary([&] {
    uint64_t next = 0;
    if (!kirino::api::allocate_monotonic(next_dvr_id, next))
      return KIRINO_LIMIT;
    auto ring = std::make_unique<kirino::dvr::BytePageRing>(store->capacity_bytes(), budget);
    ring->start_at(received_end);
    auto next_index = std::make_unique<kirino::dvr::TransportIndex>(identity, next, limits, budget);
    KirinoObservationID observation = normalization_observation;
    if (!preserve_reception) {
      auto status = kirino::next_acquisition(*identity, observation);
      if (status != KIRINO_OK)
        return status;
    }
    id = next;
    store = std::move(ring);
    index = std::move(next_index);
    window = {};
    normalization_observation = observation;
    reason = KIRINO_DVR_PENDING;
    if (!preserve_reception) {
      framer->clear();
      fed = false;
      raw_source = {};
      reception_id = connection_revision = 0;
      finished = false;
    }
    changed.notify_all();
    return KIRINO_OK;
  });
}
