// SPDX-License-Identifier: MPL-2.0
#include "archive.hpp"
#include "api/monotonic_id.hpp"
#include "input/input_internal.hpp"
#include "limits.hpp"
#include "recording_job.hpp"
#include "transport_index.hpp"
#include <algorithm>

namespace {
std::atomic<uint64_t> next_dvr_id{1};
}

namespace kirino::dvr {
std::optional<KirinoDVRTransport> classify(std::span<const uint8_t> bytes, bool final) noexcept {
  // TS: five sync bytes at a 188, 192 (4-byte prefix) or 204 byte stride.
  for (auto [stride, skip] : {std::pair<size_t, size_t>{188, 0}, {192, 4}, {204, 0}})
    for (size_t start = 0; start < stride && start + skip + 4 * stride < bytes.size(); ++start) {
      size_t k = 0;
      while (k < 5 && bytes[start + skip + k * stride] == 0x47)
        ++k;
      if (k == 5)
        return KIRINO_DVR_TRANSPORT_TS;
    }
  // TLV: three chained complete packets.
  for (size_t start = 0; start + 4 <= bytes.size(); ++start) {
    size_t at = start, chained = 0;
    while (chained < 3 && at + 4 <= bytes.size() && TLVFramer::header(bytes.subspan(at, 2))) {
      const auto next = at + 4 + (size_t(bytes[at + 2]) << 8 | bytes[at + 3]);
      if (next > bytes.size())
        break;
      at = next;
      ++chained;
    }
    if (chained == 3)
      return KIRINO_DVR_TRANSPORT_TLV;
  }
  if (!final) {
    if (!bytes.empty() && bytes[0] == 0x47)
      return KIRINO_DVR_TRANSPORT_TS;
    return {};
  }
  return KIRINO_DVR_TRANSPORT_TS;
}

} // namespace kirino::dvr

KirinoDVR::KirinoDVR(KirinoSourceIdentity *source, KirinoDVRLimits l)
    : limits(kirino::dvr::resolve_limits(l)) {
  if (!kirino::api::allocate_monotonic(next_dvr_id, id))
    throw kirino::api::Error{KIRINO_LIMIT};
  kirino::dvr::validate_limits(l);
  auto layout = kirino::dvr::budget_layout(l);
  auto capacity = layout.history_capacity;
  if (layout.live_bytes > l.max_total_bytes)
    throw kirino::dvr::ResourceError(KIRINO_DVR_RESOURCE_TOTAL, KIRINO_DVR_UNIT_BYTES,
                                     layout.live_bytes, 0, l.max_total_bytes);
  budget =
      std::make_shared<kirino::dvr::Budget>(size_t(l.max_total_bytes), KIRINO_DVR_RESOURCE_TOTAL,
                                            size_t(l.max_total_bytes) - layout.live_bytes);
  snapshots = std::make_shared<kirino::dvr::Budget>(size_t(l.max_snapshot_bytes),
                                                    KIRINO_DVR_RESOURCE_SNAPSHOT);
  readers = std::make_shared<kirino::dvr::Budget>(size_t(l.max_reader_bytes),
                                                  KIRINO_DVR_RESOURCE_READER_BYTES);
  export_pins = std::make_shared<kirino::dvr::Budget>(size_t(l.max_export_pin_bytes),
                                                      KIRINO_DVR_RESOURCE_EXPORT_PIN);
  if (capacity) {
    control = budget->reserve(layout.framing_bytes, kirino::dvr::LeaseKind::storage,
                              kirino::dvr::AllocationDomain::history);
    prefix.reserve(classify_bytes);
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
      index = std::make_unique<kirino::dvr::TransportIndex>(identity, id, limits, budget);
  } catch (...) {
    kirino_source_identity_release(identity);
    throw;
  }
}

KirinoDVR::~KirinoDVR() { kirino_source_identity_release(identity); }

template <class Observe> void KirinoDVR::retain(std::span<const uint8_t> bytes, Observe &&observe) {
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
    observe(offset);
  } catch (const kirino::dvr::ResourceError &error) {
    end_history(kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_PACKET, error), offset);
    return;
  } catch (const kirino::api::Error &error) {
    end_history(kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_PACKET, error), offset);
    return;
  } catch (const std::bad_alloc &) {
    end_history(
        kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_PACKET, kirino::api::Error{KIRINO_NO_MEMORY}),
        offset);
    return;
  }
  reason = KIRINO_DVR_AVAILABLE;
  if (window.state == KIRINO_DVR_ACTIVE) {
    window.accepted_end = store->end();
    if (window.accepted_end >= window.limit_offset)
      seal_future();
  }
}

void KirinoDVR::packet(std::span<const uint8_t> bytes, uint64_t raw, size_t stride) {
  retain(bytes,
         [&](uint64_t offset) { ts_index()->observe(bytes, offset, raw, stride, read_begin()); });
}

void KirinoDVR::tlv_packet(std::span<const uint8_t> bytes, uint64_t raw) {
  retain(bytes, [&](uint64_t offset) { tlv_index()->observe(bytes, offset, raw, read_begin()); });
}

template <class Gap> static void history_gap(KirinoDVR &d, Gap &&gap) {
  if (!d.index || d.window.state == KIRINO_DVR_SEALED)
    return;
  d.reason = KIRINO_DVR_TIMELINE_BOUNDARY;
  try {
    gap(d.store->end());
  } catch (const kirino::dvr::ResourceError &error) {
    d.end_history(kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_GAP, error), d.store->end());
  } catch (const kirino::api::Error &error) {
    d.end_history(kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_GAP, error), d.store->end());
  } catch (const std::bad_alloc &) {
    d.end_history(
        kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_GAP, kirino::api::Error{KIRINO_NO_MEMORY}),
        d.store->end());
  }
}

void KirinoDVR::gap(uint64_t) {
  history_gap(*this, [&](uint64_t end) { ts_index()->gap(end); });
  for (auto &[id, job] : jobs) {
    (void)id;
    if (job->recording)
      job->recording->gap();
  }
}

void KirinoDVR::tlv_gap(uint64_t) {
  history_gap(*this, [&](uint64_t end) { tlv_index()->gap(end); });
  for (auto &[id, job] : jobs) {
    (void)id;
    if (job->recording)
      job->recording->gap();
  }
}

kirino::dvr::TransportIndex *KirinoDVR::ts_index() const {
  return index && index->transport() == KIRINO_DVR_TRANSPORT_TS
             ? static_cast<kirino::dvr::TransportIndex *>(index.get())
             : nullptr;
}

kirino::dvr::TLVIndex *KirinoDVR::tlv_index() const {
  return index && index->transport() == KIRINO_DVR_TRANSPORT_TLV
             ? static_cast<kirino::dvr::TLVIndex *>(index.get())
             : nullptr;
}

std::unique_ptr<kirino::dvr::HistoryIndex> KirinoDVR::make_index(uint64_t next) {
  if (transport == KIRINO_DVR_TRANSPORT_TLV) {
    // One parser reservation per history, kept across restarts.
    if (!tlv_allocation)
      tlv_allocation =
          budget->reserve(kirino::dvr::TLVIndex::parse_bytes, kirino::dvr::LeaseKind::reservation,
                          kirino::dvr::AllocationDomain::history);
    return std::make_unique<kirino::dvr::TLVIndex>(identity, next, limits, budget);
  }
  return std::make_unique<kirino::dvr::TransportIndex>(identity, next, limits, budget);
}

void KirinoDVR::framed_recording() {
  if (tlv_framer)
    return;
  if (!control) {
    auto allocation = budget->reserve(kirino::dvr::budget_layout(limits).framing_bytes);
    prefix.reserve(classify_bytes);
    control = std::move(allocation);
  }
  tlv_framer = std::make_unique<kirino::dvr::TLVFramer>();
}

void KirinoDVR::identify(KirinoDVRTransport kind) {
  transport_identified = true;
  transport = kind;
  if (kind != KIRINO_DVR_TRANSPORT_TLV)
    return;
  // A recording admitted before identification saves the original TLV too.
  for (auto &[job_id, job] : jobs) {
    (void)job_id;
    if (job->recording)
      job->recording->use_tlv();
  }
  if (!store) {
    if (jobs.empty())
      return;
    try {
      framed_recording();
    } catch (const std::exception &) {
      for (auto &[job_id, job] : jobs) {
        (void)job_id;
        if (job->recording)
          job->recording->finish(KIRINO_TS_QUEUE_LIMIT);
      }
    }
    return;
  }
  // On failure the empty TS index stays in place and never observes TLV.
  try {
    framed_recording();
    auto next = make_index(id);
    index = std::move(next);
  } catch (const kirino::dvr::ResourceError &error) {
    end_history(kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_PACKET, error), received_end);
  } catch (const kirino::api::Error &error) {
    end_history(kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_PACKET, error), received_end);
  }
}

void KirinoDVR::ingest(std::span<const uint8_t> bytes, uint64_t offset, bool eof) {
  if (transport == KIRINO_DVR_TRANSPORT_TLV) {
    if (tlv_framer && !bytes.empty())
      tlv_framer->feed(bytes, offset, *this);
    return;
  }
  if (!framer)
    return;
  if (!bytes.empty() && framer->has_gap_before(offset)) {
    gap(framer->next_offset());
    framer->clear();
  }
  framer->feed(bytes, offset, eof, *this);
}

void KirinoDVR::flush_prefix(bool final) {
  auto kind = kirino::dvr::classify(prefix, final || prefix.size() >= classify_bytes);
  if (!kind)
    return;
  identify(*kind);
  std::vector<uint8_t> held;
  held.swap(prefix);
  ingest(held, prefix_offset, false);
}

void KirinoDVR::feed(std::span<const uint8_t> bytes, uint64_t offset) {
  if (!control && !bytes.empty()) {
    auto allocation = budget->reserve(kirino::dvr::budget_layout(limits).framing_bytes);
    prefix.reserve(classify_bytes);
    control = std::move(allocation);
  }
  if (transport_identified) {
    ingest(bytes, offset, false);
    return;
  }
  if (!prefix.empty() && prefix_offset + prefix.size() != offset) {
    // A raw discontinuity before identification: decide on what was held.
    flush_prefix(true);
    ingest(bytes, offset, false);
    return;
  }
  if (prefix.empty())
    prefix_offset = offset;
  while (!bytes.empty() && !transport_identified) {
    auto n = std::min(bytes.size(), classify_bytes - prefix.size());
    prefix.insert(prefix.end(), bytes.begin(), bytes.begin() + ptrdiff_t(n));
    bytes = bytes.subspan(n);
    offset += n;
    flush_prefix(false);
  }
  if (!bytes.empty())
    ingest(bytes, offset, false);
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
  last_history_end = {KIRINO_DVR_HISTORY_FUTURE_LIMIT,
                      id,
                      reception_id,
                      connection_revision,
                      last_history_end.event_revision + 1,
                      window.accepted_end,
                      {}};
}

void KirinoDVR::end_history(KirinoDVRFailureDetail detail, uint64_t end) {
  auto why = detail.native_status == KIRINO_LIMIT ? KIRINO_DVR_LIMIT : KIRINO_DVR_HISTORY_FAILED;
  detail.has_reason = true;
  detail.reason = why;
  auto capacity = detail.native_status == KIRINO_LIMIT && detail.has_resource &&
                  (detail.resource.kind == KIRINO_DVR_RESOURCE_INDEX ||
                   detail.resource.kind == KIRINO_DVR_RESOURCE_TOTAL ||
                   detail.resource.kind == KIRINO_DVR_RESOURCE_HISTORY);
  last_history_end = {capacity ? KIRINO_DVR_HISTORY_CAPACITY_LIMIT : KIRINO_DVR_HISTORY_FAILURE,
                      id,
                      reception_id,
                      connection_revision,
                      last_history_end.event_revision + 1,
                      end,
                      detail};
  seal_history(why, end);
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

KirinoStatus KirinoDVR::clear(bool preserve_reception, KirinoDVRFailureDetail *detail) {
  if (!store)
    return KIRINO_UNSUPPORTED;
  return reset(preserve_reception, detail);
}

KirinoStatus KirinoDVR::reset(bool preserve_reception, KirinoDVRFailureDetail *detail,
                              KirinoSourceID raw, uint64_t reception, uint64_t revision) {
  suspend_entry();
  return kirino::dvr::boundary(
      [&] {
        uint64_t next = 0;
        if (!kirino::api::allocate_monotonic(next_dvr_id, next))
          return KIRINO_LIMIT;
        auto ring =
            store ? std::make_unique<kirino::dvr::BytePageRing>(store->capacity_bytes(), budget)
                  : nullptr;
        if (ring)
          ring->start_at(received_end);
        auto next_index = store ? make_index(next) : nullptr;
        KirinoObservationID observation = normalization_observation;
        if (!preserve_reception && framer) {
          auto status = kirino::next_acquisition(*identity, observation);
          if (status != KIRINO_OK)
            return status;
        }
        id = next;
        store = std::move(ring);
        index = std::move(next_index);
        window = {};
        normalization_observation = observation;
        reason = store ? KIRINO_DVR_PENDING : KIRINO_DVR_DISABLED;
        if (!preserve_reception) {
          if (framer)
            framer->clear();
          if (tlv_framer)
            tlv_framer->clear();
          fed = false;
          raw_source = raw;
          reception_id = reception;
          connection_revision = revision;
          finished = false;
        }
        reopen_entry();
        changed.notify_all();
        return KIRINO_OK;
      },
      detail);
}
