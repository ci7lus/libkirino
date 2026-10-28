// SPDX-License-Identifier: MPL-2.0
#include "entry.hpp"
#include "failure.hpp"
#include "transport_index.hpp"

KirinoDVRPreparedEntry::KirinoDVRPreparedEntry(KirinoDVR *d)
    : owner(d), control_revision(d->control_revision), raw_source(d->raw_source),
      reception(d->reception_id), connection_revision(d->connection_revision),
      lease(d->budget->reserve(sizeof(KirinoDVRPreparedEntry))) {
  kirino_dvr_retain(d);
}

KirinoDVRPreparedEntry::~KirinoDVRPreparedEntry() {
  if (published)
    kirino_dvr_entry_abort(this);
  kirino_dvr_reader_release(view.reader);
  kirino_dvr_snapshot_release(view.snapshot);
  kirino_dvr_release(owner);
}

namespace {
KirinoStatus reject(KirinoDVRFailureDetail *detail, KirinoDVRReason reason) {
  if (detail) {
    detail->has_reason = true;
    detail->reason = reason;
  }
  return KIRINO_SOURCE_CHANGED;
}
} // namespace

extern "C" {
KirinoStatus kirino_dvr_entry_prepare(KirinoDVR *d, const KirinoDVRPosition *pos,
                                      KirinoDVRPreparedEntry **out,
                                      KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_ENTRY_PREPARE, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = nullptr;
    if (!d || !pos)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    if (!d->entry_admission || d->prepared_entry || d->window.state != KIRINO_DVR_ROLLING)
      return KIRINO_INVALID_DATA;
    if (d->finished)
      return KIRINO_END;
    if (!d->index)
      return reject(detail, KIRINO_DVR_DISABLED);
    if (pos->dvr_id != d->id || pos->source.value != kirino_source_identity_id(d->identity).value ||
        pos->service.source.value != pos->source.value)
      return reject(detail, KIRINO_DVR_STALE_IDENTITY);
    auto point = d->index->find(*pos);
    if (!point)
      return reject(detail, KIRINO_DVR_POSITION_UNAVAILABLE);
    auto anchor = point->end_offset;
    auto past = d->limits.max_past_bytes / 188 * 188,
         future = d->limits.max_future_bytes / 188 * 188;
    if (anchor > UINT64_MAX - future)
      return KIRINO_INVALID_DATA;
    auto lower = std::max(d->store->begin(), anchor > past ? anchor - past : 0);
    auto upper = std::min(d->store->end(), anchor + future);
    auto rap = d->index->access_point(*pos, lower, upper);
    if (!rap)
      return reject(detail, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
    if (d->reader_count >= d->limits.max_readers) {
      kirino::dvr::resource_limit(detail, KIRINO_DVR_RESOURCE_READER_COUNT, KIRINO_DVR_UNIT_COUNT,
                                  1, d->reader_count, d->limits.max_readers);
      return KIRINO_LIMIT;
    }
    auto ticket = std::make_unique<KirinoDVRPreparedEntry>(d);
    auto window = KirinoDVRWindowResult{KIRINO_DVR_AVAILABLE,
                                        KIRINO_DVR_ACTIVE,
                                        *pos,
                                        lower,
                                        anchor + future,
                                        upper,
                                        d->index->playable_end(lower, upper)};
    if (d->store->end() >= window.limit_offset) {
      window.state = KIRINO_DVR_SEALED;
      window.reason = KIRINO_DVR_FUTURE_LIMIT;
    }
    ticket->boundary_end = d->index->boundary_end(pos->service, pos->timeline_epoch, UINT64_MAX);
    ticket->view.prepared_window = window;
    ticket->view.history_generation = d->id;
    ticket->view.snapshot = d->snapshot(window).release();
    auto clock = KirinoDVRClockBinding{KIRINO_DVR_NORMALIZED_TS,
                                       d->id,
                                       pos->source,
                                       pos->service,
                                       pos->timeline_epoch,
                                       rap->bootstrap->begin,
                                       rap->end_offset,
                                       rap->bootstrap->pcr_offset,
                                       rap->bootstrap->raw_pcr,
                                       rap->bootstrap->expanded_pcr,
                                       pos->pts90k,
                                       rap->ts_service_id};
    ticket->view.reader = new KirinoDVRReader(d, *pos, clock, true);
    ticket->view.requested = *pos;
    ticket->view.access_point = rap->position;
    ticket->view.clock = clock;
    ++d->reader_count;
    d->prepared_entry = ticket.get();
    ticket->published = true;
    *out = ticket.release();
    return KIRINO_OK;
  });
}

const KirinoDVRPreparedEntryView *kirino_dvr_entry_view(const KirinoDVRPreparedEntry *entry) {
  return entry && entry->state == KirinoDVRPreparedEntry::State::prepared ? &entry->view : nullptr;
}

KirinoStatus kirino_dvr_entry_commit(KirinoDVRPreparedEntry *entry, KirinoDVREntryResult *out,
                                     KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_ENTRY_COMMIT, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = {};
    if (!entry)
      return KIRINO_INVALID_DATA;
    auto d = entry->owner;
    std::lock_guard lock(d->mutex);
    if (entry->state != KirinoDVRPreparedEntry::State::prepared)
      return KIRINO_INVALID_DATA;
    const auto &v = entry->view;
    if (!d->entry_admission || d->prepared_entry != entry ||
        entry->control_revision != d->control_revision || v.history_generation != d->id ||
        d->finished || d->window.state != KIRINO_DVR_ROLLING ||
        entry->raw_source.value != d->raw_source.value || entry->reception != d->reception_id ||
        entry->connection_revision != d->connection_revision)
      return reject(detail, KIRINO_DVR_STALE_IDENTITY);
    if (d->store->begin() > v.prepared_window.begin_offset)
      return reject(detail, KIRINO_DVR_POSITION_EVICTED);
    auto point = d->index->find(v.requested);
    auto rap = d->index->access_point(v.requested, v.prepared_window.begin_offset, d->store->end());
    if (!point || !rap || rap->position.pes_offset != v.access_point.pes_offset ||
        !rap->bootstrap || rap->bootstrap->begin != v.clock.bootstrap_begin ||
        d->index->boundary_end(v.requested.service, v.requested.timeline_epoch, UINT64_MAX) !=
            entry->boundary_end)
      return reject(detail, KIRINO_DVR_TIMELINE_BOUNDARY);
    const auto snapshot = kirino_dvr_snapshot_view(v.snapshot);
    for (size_t i = 0; i < snapshot->range_count; ++i)
      if (!d->index->find(snapshot->ranges[i].begin))
        return reject(detail, KIRINO_DVR_POSITION_EVICTED);
    d->window = v.prepared_window;
    d->window.state = KIRINO_DVR_ACTIVE;
    d->window.reason = KIRINO_DVR_AVAILABLE;
    d->window.accepted_end = d->read_end();
    d->window.playable_end = d->index->playable_end(d->read_begin(), d->read_end());
    d->index->protect_window(true);
    if (d->store->end() >= d->window.limit_offset)
      d->seal_future();
    entry->view.reader->state = KirinoDVRReader::State::active;
    entry->state = KirinoDVRPreparedEntry::State::committed;
    d->prepared_entry = nullptr;
    *out = {v.reader, v.snapshot, v.requested, v.access_point, v.clock, d->window, d->id};
    entry->view.reader = nullptr;
    entry->view.snapshot = nullptr;
    return KIRINO_OK;
  });
}

void kirino_dvr_entry_abort(KirinoDVRPreparedEntry *entry) {
  if (!entry)
    return;
  auto d = entry->owner;
  std::lock_guard lock(d->mutex);
  if (entry->state != KirinoDVRPreparedEntry::State::prepared)
    return;
  if (entry->published) {
    --d->reader_count;
    d->prepared_entry = nullptr;
  }
  entry->state = KirinoDVRPreparedEntry::State::aborted;
  if (entry->view.reader)
    entry->view.reader->state = KirinoDVRReader::State::aborted;
}

void kirino_dvr_entry_release(KirinoDVRPreparedEntry *entry) { delete entry; }

uint64_t kirino_dvr_entry_suspend(KirinoDVR *d) {
  if (!d)
    return 0;
  std::lock_guard lock(d->mutex);
  d->suspend_entry();
  return d->control_revision;
}

KirinoStatus kirino_dvr_entry_restore_admission(KirinoDVR *d, uint64_t revision) {
  if (!d)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->finished || d->control_revision != revision)
    return KIRINO_SOURCE_CHANGED;
  d->entry_admission = true;
  return KIRINO_OK;
}
}
