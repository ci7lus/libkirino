// SPDX-License-Identifier: MPL-2.0
#include "reader.hpp"
#include "dvr/failure.hpp"
#include "transport_index.hpp"
#include <algorithm>

namespace {
bool same_source(KirinoDVR *d, const KirinoDVRPosition &p) {
  return p.dvr_id == d->id && p.source.value == kirino_source_identity_id(d->identity).value &&
         p.service.source.value == p.source.value && p.index_revision <= d->index->revision();
}
} // namespace

KirinoDVRReader::KirinoDVRReader(KirinoDVR *d, KirinoDVRPosition p, KirinoDVRClockBinding c,
                                 bool prepared)
    : owner(d), requested(p), clock(c), cursor(c.bootstrap_begin),
      parent_lease(d->budget->reserve(sizeof(KirinoDVRReader))),
      reader_lease(d->readers->reserve(sizeof(KirinoDVRReader))) {
  kirino_dvr_retain(d);
  state = prepared ? State::prepared : State::active;
  if (!prepared)
    ++d->reader_count;
}

KirinoDVRReader::~KirinoDVRReader() {
  if (remote)
    return;
  if (state == State::active) {
    std::lock_guard lock(owner->mutex);
    --owner->reader_count;
  }
  kirino_dvr_release(owner);
}

KirinoSourceInfo KirinoDVRReader::info() const {
  if (remote)
    return remote->info();
  std::lock_guard lock(owner->mutex);
  if (state != State::active)
    return {};
  bool finite = owner->finished || owner->window.state == KIRINO_DVR_SEALED;
  auto boundary =
      owner->index->boundary_end(requested.service, requested.timeline_epoch, UINT64_MAX);
  auto end = std::min(boundary, owner->read_end());
  if (boundary != UINT64_MAX)
    finite = true;
  return {finite, !cancelled, finite, end};
}

KirinoReadResult KirinoDVRReader::read(uint8_t *bytes, size_t maximum) {
  if (remote)
    return remote->read(bytes, maximum);
  if (!bytes || !maximum)
    return {KIRINO_INVALID_DATA, 0, cursor};
  std::unique_lock lock(owner->mutex);
  for (;;) {
    if (state != State::active)
      return {state == State::prepared ? KIRINO_AGAIN : KIRINO_CANCELLED, 0, cursor};
    if (clock.dvr_id != owner->id) {
      reason = KIRINO_DVR_STALE_IDENTITY;
      return {KIRINO_SOURCE_CHANGED, 0, cursor};
    }
    if (cancelled || (owner->finished && owner->reason == KIRINO_DVR_CANCELLED)) {
      reason = KIRINO_DVR_CANCELLED;
      return {KIRINO_CANCELLED, 0, cursor};
    }
    if (interrupted) {
      interrupted = false;
      return {KIRINO_AGAIN, 0, cursor};
    }
    if (cursor < owner->read_begin()) {
      reason = KIRINO_DVR_POSITION_EVICTED;
      return {KIRINO_LIMIT, 0, cursor};
    }
    auto boundary =
        owner->index->boundary_end(requested.service, requested.timeline_epoch, UINT64_MAX);
    auto end = std::min(boundary, owner->read_end());
    if (cursor >= boundary) {
      reason = KIRINO_DVR_TIMELINE_BOUNDARY;
      return {KIRINO_SOURCE_CHANGED, 0, cursor};
    }
    if (cursor < end) {
      auto n = size_t(std::min<uint64_t>({maximum, uint64_t(65424), end - cursor}));
      auto at = cursor;
      auto count = owner->store->copy(cursor, {bytes, n});
      cursor += count;
      return {KIRINO_OK, count, at};
    }
    if (owner->finished || owner->window.state == KIRINO_DVR_SEALED) {
      auto end_reason =
          owner->window.state == KIRINO_DVR_SEALED ? owner->window.reason : owner->reason;
      reason = end_reason == KIRINO_DVR_CANCELLED      ? KIRINO_DVR_CANCELLED
               : end_reason == KIRINO_DVR_LIMIT        ? KIRINO_DVR_LIMIT
               : end_reason == KIRINO_DVR_INPUT_FAILED ? KIRINO_DVR_INPUT_FAILED
                                                       : KIRINO_DVR_INPUT_ENDED;
      auto status = reason == KIRINO_DVR_CANCELLED      ? KIRINO_CANCELLED
                    : reason == KIRINO_DVR_LIMIT        ? KIRINO_LIMIT
                    : reason == KIRINO_DVR_INPUT_FAILED ? KIRINO_IO_ERROR
                                                        : KIRINO_END;
      return {status, 0, cursor};
    }
    owner->changed.wait(lock);
  }
}

bool KirinoDVRReader::would_wait() {
  if (remote)
    return false;
  std::lock_guard lock(owner->mutex);
  if (state != State::active || clock.dvr_id != owner->id || cancelled || interrupted ||
      owner->finished || owner->window.state == KIRINO_DVR_SEALED || cursor < owner->read_begin())
    return false;
  auto boundary =
      owner->index->boundary_end(requested.service, requested.timeline_epoch, UINT64_MAX);
  return cursor < boundary && cursor >= std::min(boundary, owner->read_end());
}

KirinoSeekResult KirinoDVRReader::seek(int64_t offset, KirinoSeekWhence whence) {
  if (remote)
    return remote->seek(offset, whence);
  std::lock_guard lock(owner->mutex);
  if (state != State::active)
    return {KIRINO_UNSUPPORTED, -1};
  if (clock.dvr_id != owner->id)
    return {KIRINO_SOURCE_CHANGED, -1};
  if (cancelled)
    return {KIRINO_CANCELLED, -1};
  auto end =
      owner->index->boundary_end(requested.service, requested.timeline_epoch, owner->read_end());
  __int128 base;
  if (whence == KIRINO_SEEK_SET)
    base = 0;
  else if (whence == KIRINO_SEEK_CUR)
    base = cursor;
  else if (whence == KIRINO_SEEK_END &&
           (owner->finished || owner->window.state == KIRINO_DVR_SEALED))
    base = end;
  else
    return {KIRINO_UNSUPPORTED, -1};
  auto target = base + offset;
  if (target < std::max(clock.bootstrap_begin, owner->read_begin()) || target > end ||
      target > INT64_MAX)
    return {KIRINO_UNSUPPORTED, -1};
  cursor = uint64_t(target);
  reason = KIRINO_DVR_AVAILABLE;
  return {KIRINO_OK, int64_t(cursor)};
}

void KirinoDVRReader::cancel() {
  if (remote) {
    std::lock_guard lock(remote->owner->mutex);
    remote->cancelled = true;
    remote->reason = KIRINO_DVR_CANCELLED;
    return;
  }
  std::lock_guard lock(owner->mutex);
  cancelled = true;
  reason = KIRINO_DVR_CANCELLED;
  owner->changed.notify_all();
}

extern "C" {
KirinoStatus kirino_dvr_reader_create(KirinoDVR *d, const KirinoDVRPosition *p,
                                      KirinoDVRReaderResult *out, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_READER, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = {};
    if (!d || !p)
      return KIRINO_INVALID_DATA;
    out->requested = *p;
    std::lock_guard lock(d->mutex);
    if (!d->index) {
      out->reason = KIRINO_DVR_DISABLED;
      return KIRINO_OK;
    }
    if (!same_source(d, *p)) {
      out->reason = KIRINO_DVR_STALE_IDENTITY;
      return KIRINO_OK;
    }
    if (d->reader_count >= d->limits.max_readers) {
      out->reason = KIRINO_DVR_LIMIT;
      kirino::dvr::resource_limit(detail, KIRINO_DVR_RESOURCE_READER_COUNT, KIRINO_DVR_UNIT_COUNT,
                                  1, d->reader_count, d->limits.max_readers);
      return KIRINO_OK;
    }
    auto rap = d->index->access_point(*p, d->read_begin(), d->read_end());
    if (!rap) {
      out->reason = KIRINO_DVR_INSUFFICIENT_BOOTSTRAP;
      return KIRINO_OK;
    }
    bool observed = false;
    for (const auto &point : d->index->points())
      if (point.position.service.value == p->service.value &&
          point.position.timeline_epoch == p->timeline_epoch &&
          point.position.pts90k >= p->pts90k && point.end_offset <= d->read_end())
        observed = true;
    if (!observed) {
      out->reason = KIRINO_DVR_POSITION_UNAVAILABLE;
      return KIRINO_OK;
    }
    auto clock = KirinoDVRClockBinding{KIRINO_DVR_NORMALIZED_TS,
                                       d->id,
                                       p->source,
                                       p->service,
                                       p->timeline_epoch,
                                       rap->bootstrap->begin,
                                       rap->end_offset,
                                       rap->bootstrap->pcr_offset,
                                       rap->bootstrap->raw_pcr,
                                       rap->bootstrap->expanded_pcr,
                                       p->pts90k,
                                       rap->ts_service_id};
    auto status = kirino::dvr::boundary(
        [&] {
          out->reader = new KirinoDVRReader(d, *p, clock);
          out->access_point = rap->position;
          out->clock = clock;
          out->reason = KIRINO_DVR_AVAILABLE;
          return KIRINO_OK;
        },
        detail);
    if (status == KIRINO_LIMIT) {
      out->reason = KIRINO_DVR_LIMIT;
      return KIRINO_OK;
    }
    return status;
  });
}

KirinoSource kirino_dvr_reader_source(KirinoDVRReader *r) {
  if (!r)
    return {};
  return {
      r,
      [](void *c) { return static_cast<KirinoDVRReader *>(c)->info(); },
      [](void *c, uint8_t *b, size_t n) { return static_cast<KirinoDVRReader *>(c)->read(b, n); },
      [](void *c, int64_t at, KirinoSeekWhence whence) {
        return static_cast<KirinoDVRReader *>(c)->seek(at, whence);
      },
      [](void *c) { static_cast<KirinoDVRReader *>(c)->cancel(); },
      [](void *c) { kirino_dvr_reader_retain(static_cast<KirinoDVRReader *>(c)); },
      [](void *c) { kirino_dvr_reader_release(static_cast<KirinoDVRReader *>(c)); }};
}

KirinoDVRReason kirino_dvr_reader_reason(const KirinoDVRReader *r) {
  if (!r)
    return KIRINO_DVR_POSITION_UNAVAILABLE;
  if (r->remote) {
    std::lock_guard lock(r->remote->owner->mutex);
    return r->remote->reason;
  }
  std::lock_guard lock(r->owner->mutex);
  return r->reason;
}

void kirino_dvr_reader_interrupt(KirinoDVRReader *r) {
  if (!r)
    return;
  if (r->remote) {
    std::lock_guard lock(r->remote->owner->mutex);
    r->remote->interrupted = true;
    return;
  }
  std::lock_guard lock(r->owner->mutex);
  r->interrupted = true;
  r->owner->changed.notify_all();
}

bool kirino_dvr_reader_would_wait(KirinoDVRReader *r) { return r && r->would_wait(); }

void kirino_dvr_reader_retain(KirinoDVRReader *r) {
  if (r)
    ++r->references;
}

void kirino_dvr_reader_release(KirinoDVRReader *r) {
  if (r && --r->references == 0)
    delete r;
}
}
