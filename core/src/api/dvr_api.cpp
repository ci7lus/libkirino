// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "dvr/archive.hpp"
#include "dvr/recording_job.hpp"
#include "dvr/transport_index.hpp"

namespace {
KirinoStatus edge_locked(KirinoDVR *d, const KirinoDVRPlaybackSelection &selection,
                         KirinoDVREdgeResult &out) {
  out = {KIRINO_DVR_POSITION_UNAVAILABLE, {}, {}, false};
  if (!d->index) {
    out.reason = KIRINO_DVR_DISABLED;
    return KIRINO_OK;
  }
  const auto &scope = selection.scope;
  if (scope.dvr_id != d->id || scope.source.value != kirino_source_identity_id(d->identity).value ||
      scope.service.source.value != scope.source.value || !scope.service.value ||
      !scope.timeline_epoch || scope.index_revision > d->index->revision()) {
    out.reason = KIRINO_DVR_STALE_IDENTITY;
    return KIRINO_OK;
  }
  if (d->window.state == KIRINO_DVR_SEALED) {
    out.reason = d->window.reason;
    return KIRINO_OK;
  }
  if (d->finished) {
    out.reason = d->reason;
    return KIRINO_OK;
  }
  if ((selection.has_video && selection.video_pid >= 8191) ||
      (selection.has_audio && selection.audio_pid >= 8191) ||
      (selection.has_video && selection.has_audio && selection.video_pid == selection.audio_pid))
    return KIRINO_INVALID_DATA;
  if (!selection.has_video && !selection.has_audio)
    return KIRINO_OK;
  if (d->index->boundary_end(scope.service, scope.timeline_epoch, UINT64_MAX) != UINT64_MAX) {
    out.reason = KIRINO_DVR_TIMELINE_BOUNDARY;
    return KIRINO_OK;
  }
  auto edge = d->index->selected_edge(selection, d->read_begin(), d->read_end());
  if (edge) {
    out.reason = KIRINO_DVR_AVAILABLE;
    out.begin = edge->first;
    out.edge = edge->second;
  }
  return KIRINO_OK;
}
} // namespace

extern "C" {
KirinoStatus kirino_dvr_create(KirinoSourceIdentity *identity, const KirinoDVRLimits *limits,
                               KirinoDVR **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!limits)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = new KirinoDVR(identity, *limits);
    return KIRINO_OK;
  });
}

KirinoSourceIdentity *kirino_dvr_identity(KirinoDVR *d) { return d ? d->identity : nullptr; }

KirinoStatus kirino_dvr_window(KirinoDVR *d, KirinoDVRWindowResult *out) {
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->window.state == KIRINO_DVR_ACTIVE)
    d->window.playable_end = d->index->playable_end(d->read_begin(), d->read_end());
  *out = d->window;
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_memory_usage(KirinoDVR *d, KirinoDVRMemoryUsage *out) {
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  *out = {d->budget->storage() + (d->index ? d->index->resident_bytes() : 0), d->budget->used(),
          d->budget->peak()};
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_bind_source(KirinoDVR *d, KirinoSourceID raw, uint64_t reception,
                                    uint64_t revision) {
  if (!d || !raw.value || !reception || !revision)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->fed || d->raw_source.value) {
    return d->raw_source.value == raw.value && d->reception_id == reception &&
                   d->connection_revision == revision
               ? KIRINO_OK
               : KIRINO_INVALID_DATA;
  }
  d->raw_source = raw;
  d->reception_id = reception;
  d->connection_revision = revision;
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_feed(KirinoDVR *d, const uint8_t *bytes, size_t size, uint64_t offset) {
  if (!d || (!bytes && size) || size > UINT64_MAX - offset)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->finished)
    return d->reason == KIRINO_DVR_CANCELLED ? KIRINO_CANCELLED : KIRINO_END;
  d->fed = d->fed || size;
  if (!d->framer)
    return KIRINO_OK;
  return kirino::api::boundary(
      [&] {
        d->framer->feed({bytes, size}, offset, false, *d);
        d->changed.notify_all();
        return KIRINO_OK;
      },
      [d](KirinoStatus status) noexcept {
        if (status == KIRINO_INVALID_DATA)
          return;
        d->finished = true;
        d->reason = status == KIRINO_LIMIT ? KIRINO_DVR_LIMIT : KIRINO_DVR_INPUT_FAILED;
        for (auto &[id, job] : d->jobs) {
          (void)id;
          if (job->recording)
            job->recording->finish(KIRINO_TS_INPUT_FAILED);
        }
        d->changed.notify_all();
      });
}

KirinoStatus kirino_dvr_finish(KirinoDVR *d, KirinoDVRReason reason) {
  if (!d || (reason != KIRINO_DVR_INPUT_ENDED && reason != KIRINO_DVR_INPUT_FAILED &&
             reason != KIRINO_DVR_FUTURE_LIMIT))
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  return kirino::api::boundary([&] {
    if (!d->finished) {
      if (d->framer)
        d->framer->feed({}, d->framer->next_offset(), true, *d);
      d->finished = true;
      d->reason = reason;
      for (auto &[id, job] : d->jobs) {
        (void)id;
        if (job->recording)
          job->recording->finish(reason == KIRINO_DVR_INPUT_FAILED ? KIRINO_TS_INPUT_FAILED
                                                                   : KIRINO_TS_INPUT_ENDED);
      }
      d->changed.notify_all();
    }
    return KIRINO_OK;
  });
}

void kirino_dvr_cancel(KirinoDVR *d) {
  if (!d)
    return;
  std::lock_guard lock(d->mutex);
  if (!d->finished) {
    d->finished = true;
    d->reason = KIRINO_DVR_CANCELLED;
  }
  for (auto &[id, job] : d->jobs) {
    (void)id;
    job->cancelled = true;
  }
  d->changed.notify_all();
}

void kirino_dvr_retain(KirinoDVR *d) {
  if (d)
    ++d->references;
}

void kirino_dvr_release(KirinoDVR *d) {
  if (d && --d->references == 0)
    delete d;
}

KirinoStatus kirino_dvr_reserve_bytes(KirinoDVR *d, size_t size, KirinoDVRBytes **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d || size > SIZE_MAX - sizeof(KirinoDVRBytes))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto lease = d->budget->reserve(size + sizeof(KirinoDVRBytes));
    *out = new KirinoDVRBytes{1, std::move(lease)};
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_clear(KirinoDVR *d, bool preserve_reception) {
  if (!d)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  return d->clear(preserve_reception);
}

KirinoStatus kirino_dvr_resolve_source_position(KirinoDVR *d, const KirinoDVRSourcePosition *proof,
                                                KirinoDVRPositionResult *out) {
  if (!d || !proof || !out)
    return KIRINO_INVALID_DATA;
  *out = {KIRINO_DVR_POSITION_UNAVAILABLE, {}};
  std::lock_guard lock(d->mutex);
  if (!d->index) {
    out->reason = KIRINO_DVR_DISABLED;
    return KIRINO_OK;
  }
  const auto source = proof->raw_observation.source.value;
  const bool normalized = source == kirino_source_identity_id(d->identity).value;
  if (!source || !proof->reception_id || !proof->connection_revision ||
      (!normalized && source != d->raw_source.value) || !proof->raw_observation.acquisition_epoch ||
      proof->reception_id != d->reception_id ||
      proof->connection_revision != d->connection_revision) {
    out->reason = KIRINO_DVR_STALE_IDENTITY;
    return KIRINO_OK;
  }
  auto offset = normalized ? std::optional<uint64_t>(proof->pes_offset)
                           : d->index->resolve_raw(proof->pes_offset);
  if (!offset)
    return KIRINO_OK;
  for (const auto &p : d->index->points())
    if (p.pes_offset == *offset && p.raw_pts == proof->raw_pts90k &&
        p.ts_service_id == proof->ts_service_id && p.retained(d->read_begin(), d->read_end())) {
      out->reason = KIRINO_DVR_AVAILABLE;
      out->position = p.position;
      break;
    }
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_live_edge(KirinoDVR *d, const KirinoDVRPlaybackSelection *selection,
                                  KirinoDVREdgeResult *out) {
  if (!d || !selection || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  return edge_locked(d, *selection, *out);
}

KirinoStatus kirino_dvr_complete_catch_up(KirinoDVR *d, const KirinoDVRPlaybackSelection *selection,
                                          int64_t current, int64_t tolerance,
                                          KirinoDVREdgeResult *out) {
  if (!d || !selection || !out || tolerance < 0 || tolerance > 45000)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  auto status = edge_locked(d, *selection, *out);
  if (status != KIRINO_OK || out->reason != KIRINO_DVR_AVAILABLE)
    return status;
  if (__int128(current) < __int128(out->begin.pts90k) - tolerance) {
    out->reason = KIRINO_DVR_POSITION_EVICTED;
    return KIRINO_OK;
  }
  auto gap = __int128(out->edge.pts90k) - current;
  if (gap < -__int128(tolerance)) {
    out->reason = KIRINO_DVR_POSITION_UNAVAILABLE;
    return KIRINO_OK;
  }
  if (gap <= tolerance) {
    d->index->protect_window(false);
    d->window = {};
    d->reason = KIRINO_DVR_AVAILABLE;
    out->completed = true;
  }
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_enter(KirinoDVR *d, const KirinoDVRPosition *pos,
                              KirinoDVRWindowResult *out) {
  if (!d || !pos || !out)
    return KIRINO_INVALID_DATA;
  *out = {};
  out->reason = KIRINO_DVR_POSITION_UNAVAILABLE;
  std::lock_guard lock(d->mutex);
  if (!d->index) {
    out->reason = KIRINO_DVR_DISABLED;
    return KIRINO_OK;
  }
  if (d->window.state != KIRINO_DVR_ROLLING)
    return KIRINO_INVALID_DATA;
  auto p = d->index->find(*pos);
  if (!p)
    return KIRINO_OK;
  auto anchor = p->end_offset;
  auto future = d->limits.max_future_bytes / 188 * 188;
  auto past = d->limits.max_past_bytes / 188 * 188;
  if (anchor > UINT64_MAX - future)
    return KIRINO_INVALID_DATA;
  const auto lower = std::max(d->store->begin(), anchor > past ? anchor - past : 0);
  const auto upper = std::min(d->store->end(), anchor + future);
  if (!d->index->access_point(*pos, lower, upper)) {
    out->reason = KIRINO_DVR_INSUFFICIENT_BOOTSTRAP;
    return KIRINO_OK;
  }
  d->window = {KIRINO_DVR_AVAILABLE,
               KIRINO_DVR_ACTIVE,
               *pos,
               std::max(d->store->begin(), anchor > past ? anchor - past : 0),
               anchor + future,
               std::min(d->store->end(), anchor + future),
               0};
  d->index->protect_window(true);
  d->window.playable_end = d->index->playable_end(d->read_begin(), d->read_end());
  if (d->store->end() >= d->window.limit_offset)
    d->seal_future();
  *out = d->window;
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_resume_rolling(KirinoDVR *d) {
  if (!d)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->window.state == KIRINO_DVR_SEALED)
    return KIRINO_END;
  if (d->index)
    d->index->protect_window(false);
  d->window = {};
  d->reason = d->store ? KIRINO_DVR_AVAILABLE : KIRINO_DVR_DISABLED;
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_snapshot(KirinoDVR *d, KirinoDVRSnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  return kirino::api::boundary([&] {
    auto count = d->index ? d->index->range_count(d->read_begin(), d->read_end()) : 0;
    if (count > (SIZE_MAX - sizeof(KirinoDVRSnapshot)) / sizeof(KirinoDVRRange))
      return KIRINO_LIMIT;
    auto bytes = sizeof(KirinoDVRSnapshot) + count * sizeof(KirinoDVRRange);
    auto parent = d->budget->reserve(bytes);
    auto quota = d->snapshots->reserve(bytes);
    auto ranges = count ? std::make_unique<KirinoDVRRange[]>(count) : nullptr;
    if (d->index)
      d->index->copy_ranges(d->read_begin(), d->read_end(), {ranges.get(), count});
    auto snapshot = std::make_unique<KirinoDVRSnapshot>();
    snapshot->parent_lease = std::move(parent);
    snapshot->snapshot_lease = std::move(quota);
    snapshot->ranges = std::move(ranges);
    if (d->window.state == KIRINO_DVR_ACTIVE)
      d->window.playable_end = d->index->playable_end(d->read_begin(), d->read_end());
    snapshot->view = {d->id,
                      kirino_source_identity_id(d->identity),
                      d->index ? d->index->revision() : 0,
                      d->read_begin(),
                      d->read_end(),
                      snapshot->ranges.get(),
                      count,
                      d->reason,
                      d->finished,
                      d->budget->storage() + (d->index ? d->index->resident_bytes() : 0),
                      d->budget->used(),
                      d->budget->peak(),
                      d->window,
                      bool(d->store)};
    *out = snapshot.release();
    return KIRINO_OK;
  });
}

const KirinoDVRSnapshotView *kirino_dvr_snapshot_view(const KirinoDVRSnapshot *s) {
  return s ? &s->view : nullptr;
}

void kirino_dvr_snapshot_retain(KirinoDVRSnapshot *s) {
  if (s)
    ++s->references;
}

void kirino_dvr_snapshot_release(KirinoDVRSnapshot *s) {
  if (s && --s->references == 0)
    delete s;
}

KirinoStatus kirino_dvr_position(const KirinoDVRSnapshot *s, size_t index, KirinoTime time,
                                 KirinoDVRPosition *out) {
  if (!s || !out || index >= s->view.range_count || !time.valid || time.timescale <= 0)
    return KIRINO_INVALID_DATA;
  const auto &range = s->ranges[index];
  if (time.epoch && time.epoch != range.begin.timeline_epoch)
    return KIRINO_INVALID_DATA;
  auto ticks = __int128(time.value) * 90000 / time.timescale;
  if (ticks < range.begin.pts90k || ticks >= range.end.pts90k)
    return KIRINO_INVALID_DATA;
  *out = range.begin;
  out->pts90k = int64_t(ticks);
  out->pes_offset = UINT64_MAX;
  out->index_revision = s->view.index_revision;
  return KIRINO_OK;
}

void kirino_dvr_bytes_retain(KirinoDVRBytes *b) {
  if (b)
    ++b->references;
}

void kirino_dvr_bytes_release(KirinoDVRBytes *b) {
  if (b && --b->references == 0)
    delete b;
}
}
