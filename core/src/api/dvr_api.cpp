// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "dvr/archive.hpp"
#include "dvr/failure.hpp"
#include "dvr/limits.hpp"
#include "dvr/reader.hpp"
#include "dvr/recording_job.hpp"
#include "dvr/transport_index.hpp"
#include "timing/clock_map.hpp"
#include "timing/mmt_origin_head.hpp"

namespace {
KirinoStatus edge_locked(KirinoDVR *d, const KirinoDVRPlaybackSelection &selection,
                         KirinoDVREdgeResult &out) {
  out = {KIRINO_DVR_POSITION_UNAVAILABLE, {}, {}, false, {}};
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
  if (scope.transport != d->index->transport()) {
    out.reason = KIRINO_DVR_STALE_IDENTITY;
    return KIRINO_OK;
  }
  if (scope.transport == KIRINO_DVR_TRANSPORT_TS &&
      ((selection.has_video && selection.video_pid >= 8191) ||
       (selection.has_audio && selection.audio_pid >= 8191) ||
       (selection.has_video && selection.has_audio && selection.video_pid == selection.audio_pid)))
    return KIRINO_INVALID_DATA;
  if (scope.transport == KIRINO_DVR_TRANSPORT_TLV && selection.has_video && selection.has_audio &&
      selection.video_track.value && selection.video_track.value == selection.audio_track.value)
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
KirinoStatus kirino_dvr_reader_seed_live_recording_origin(KirinoDVRReader *reader,
                                                          KirinoAnalysis *analysis,
                                                          const KirinoRecordingOrigin *origin,
                                                          uint64_t reception, uint64_t connection) {
  if (!reader || !analysis || !origin || !reception || !connection)
    return KIRINO_INVALID_DATA;
  if (!reader->owner || !analysis->mmt() || origin->view.transport.kind != KIRINO_TRANSPORT_MMT)
    return KIRINO_UNSUPPORTED;
  if (analysis->mmt()->has_offset() || !analysis->mmt()->continuous())
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&]() -> KirinoStatus {
    auto &owner = *reader->owner;
    std::lock_guard lock(owner.mutex);
    if (reader->cancelled || reader->state != KirinoDVRReader::State::active)
      return KIRINO_CANCELLED;
    const auto &clock = reader->clock;
    if (clock.transport != KIRINO_DVR_TRANSPORT_TLV || !owner.tlv_index())
      return KIRINO_UNSUPPORTED;
    if (clock.dvr_id != owner.id || reader->requested.dvr_id != owner.id ||
        reader->requested.service.value != clock.service.value ||
        reader->requested.timeline_epoch != clock.timeline_epoch ||
        clock.service.source.value != clock.source.value ||
        kirino_analysis_identity(analysis) != owner.identity ||
        clock.source.value != kirino_source_identity_id(owner.identity).value ||
        owner.raw_source.value != origin->view.source.value || owner.reception_id != reception ||
        owner.connection_revision != connection)
      return KIRINO_SOURCE_CHANGED;
    const auto &view = origin->view;
    const auto &proof = origin->mmt_head;
    if (!proof || !proof->native_head || !view.head_coverage || !view.estimated_utc.valid ||
        !view.media_origin.valid || view.media_origin.timescale <= 0 ||
        view.reliability != KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED ||
        view.precision != KIRINO_RECORDING_PRECISION_BOUNDED)
      return KIRINO_AGAIN;
    if (proof->observation.source.value != view.source.value ||
        proof->origin_identity != view.origin_identity ||
        proof->continuity_identity != view.continuity_identity)
      return KIRINO_SOURCE_CHANGED;
    uint64_t anchor = 0;
    auto status =
        owner.tlv_index()->admit_live_origin(*proof, clock, view.first_anchor_offset, anchor);
    if (status != KIRINO_OK)
      return status;
    int64_t old_media = 0;
    if (!kirino::time::rescale_to_microseconds(
            view.media_origin.value, {1, uint32_t(view.media_origin.timescale)}, old_media))
      return KIRINO_SOURCE_CHANGED;
    const auto shifted =
        __int128(old_media) + proof->timeline_origin_us - clock.tlv.timeline_origin_us;
    if (shifted < INT64_MIN || shifted > INT64_MAX)
      return KIRINO_SOURCE_CHANGED;
    if (analysis->mmt()->has_pending_dvr_origin(*origin, clock.service,
                                                owner.normalization_observation.acquisition_epoch,
                                                clock.tlv.timeline_origin_us))
      return KIRINO_OK;
    if (analysis->mmt()->recording_origin().view().revision == UINT64_MAX)
      return KIRINO_LIMIT;
    auto budget = analysis->mmt()->budget();
    auto target = kirino::timing::copy_recording_origin(
        *origin, budget, analysis->mmt()->recording_origin().view().revision + 1);
    auto admitted = std::make_shared<kirino::timing::MMTOriginHeadCertificate>();
    admitted->reservation = std::make_unique<kirino::analysis::Reservation>(
        budget, kirino::analysis::Usage{0, 0, sizeof(*admitted) + proof->package.size() + 256, 1});
    admitted->observation = proof->observation;
    admitted->origin_identity = proof->origin_identity;
    admitted->continuity_identity = proof->continuity_identity;
    admitted->coverage_begin = proof->coverage_begin;
    admitted->coverage_end = proof->coverage_end;
    admitted->source_revision = view.revision;
    admitted->timeline_origin_us = clock.tlv.timeline_origin_us;
    admitted->context = proof->context;
    admitted->flow = proof->flow;
    admitted->package = proof->package;
    admitted->native_head = false;
    target->view.source = clock.source;
    target->view.service = clock.service;
    target->view.origin_identity = owner.normalization_observation.acquisition_epoch;
    target->view.continuity_identity = (target->view.origin_identity << 32) | clock.timeline_epoch;
    target->view.media_origin = {int64_t(shifted), 1000000, 0, true};
    target->view.first_anchor_offset = anchor;
    target->mmt_head = admitted;
    target->transport_owner = admitted;
    target->view.transport.value.mmt = {kirino::mmt::context_view(admitted->context),
                                        {admitted->package.data(), admitted->package.size()}};
    const auto seeded = analysis->mmt()->seed_recording_origin(*target);
    kirino_recording_origin_release(target.release());
    return seeded;
  });
}

KirinoStatus kirino_dvr_reader_update_recording_origin(KirinoDVRReader *reader,
                                                       KirinoAnalysis *analysis) {
  if (!reader || !analysis)
    return KIRINO_INVALID_DATA;
  if (!reader->owner || !analysis->ts())
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary([&]() -> KirinoStatus {
    auto &owner = *reader->owner;
    std::lock_guard lock(owner.mutex);
    if (reader->cancelled || reader->state == KirinoDVRReader::State::aborted)
      return KIRINO_CANCELLED;
    if (reader->clock.transport != KIRINO_DVR_TRANSPORT_TS ||
        reader->clock.coordinate_kind != KIRINO_DVR_NORMALIZED_TS || !owner.ts_index())
      return KIRINO_UNSUPPORTED;
    auto &state = *analysis->ts();
    const auto &requested = reader->requested;
    if (requested.dvr_id != owner.id || reader->clock.dvr_id != owner.id ||
        requested.source.value != kirino_source_identity_id(owner.identity).value ||
        requested.source.value != state.summary.observation.source.value ||
        requested.service.source.value != requested.source.value ||
        requested.service.value != reader->clock.service.value ||
        requested.timeline_epoch != reader->clock.timeline_epoch ||
        !state.accepts_service(requested.service) ||
        (state.selected_sid && state.selected_sid != reader->clock.ts_service_id))
      return KIRINO_SOURCE_CHANGED;
    if (state.clocks && !state.clocks->accepts_dvr_service(reader->clock.ts_service_id))
      return KIRINO_SOURCE_CHANGED;
    if (!state.clocks || !state.clocks->has_dvr_binding())
      return KIRINO_AGAIN;
    if (!state.clocks->matches_dvr(reader->clock))
      return KIRINO_SOURCE_CHANGED;
    std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)> origin(
        owner.ts_index()->recording_origin(requested.service, requested.timeline_epoch),
        kirino_recording_origin_release);
    if (origin && origin->view.reason == KIRINO_RECORDING_REASON_LIMIT)
      return KIRINO_LIMIT;
    if (!origin || !origin->view.media_origin.valid)
      return KIRINO_AGAIN;
    if (origin->view.source.value != requested.source.value ||
        origin->view.service.value != requested.service.value ||
        origin->view.transport.kind != KIRINO_TRANSPORT_TS ||
        origin->view.transport.value.ts.service_id != reader->clock.ts_service_id)
      return KIRINO_SOURCE_CHANGED;
    state.update_dvr_recording_origin(*origin);
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_validate_limits(const KirinoDVRLimits *limits,
                                        KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_CREATE, [&]() -> KirinoStatus {
    if (!limits)
      return KIRINO_INVALID_DATA;
    kirino::dvr::validate_limits(*limits);
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_recommended_total_bytes(const KirinoDVRLimits *limits, uint64_t *out,
                                                KirinoDVRFailureDetail *detail) {
  if (out)
    *out = 0;
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_CREATE, [&]() -> KirinoStatus {
    if (!limits || !out)
      return KIRINO_INVALID_DATA;
    *out = kirino::dvr::budget_layout(*limits).recommended_bytes;
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_create(KirinoSourceIdentity *identity, const KirinoDVRLimits *limits,
                               KirinoDVR **out, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_CREATE, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = nullptr;
    if (!limits)
      return KIRINO_INVALID_DATA;
    return kirino::dvr::boundary(
        [&] {
          *out = new KirinoDVR(identity, *limits);
          return KIRINO_OK;
        },
        detail);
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

bool kirino_dvr_sealed_history_end(KirinoDVR *d, KirinoDVRHistoryEnd *out) {
  if (!d || !out)
    return false;
  std::lock_guard lock(d->mutex);
  if (d->window.state != KIRINO_DVR_SEALED)
    return false;
  *out = d->last_history_end;
  return true;
}

KirinoStatus kirino_dvr_memory_usage(KirinoDVR *d, KirinoDVRMemoryUsage *out) {
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  *out = {d->budget->storage() + (d->index ? d->index->resident_bytes() : 0), d->budget->used(),
          d->budget->peak()};
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_status(KirinoDVR *d, KirinoDVRStatus *out) {
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->window.state == KIRINO_DVR_ACTIVE)
    d->window.playable_end = d->index->playable_end(d->read_begin(), d->read_end());
  *out = {d->id,
          kirino_source_identity_id(d->identity),
          d->raw_source,
          d->reception_id,
          d->connection_revision,
          d->reader_count,
          d->jobs.size(),
          bool(d->store),
          d->finished,
          d->reason,
          d->window,
          {d->budget->storage() + (d->index ? d->index->resident_bytes() : 0), d->budget->used(),
           d->budget->peak()},
          d->limits,
          d->snapshots->used(),
          d->readers->used(),
          d->export_pins->used(),
          d->last_history_end,
          d->transport,
          d->transport_identified};
  return KIRINO_OK;
}

KirinoStatus kirino_dvr_bind_source(KirinoDVR *d, KirinoSourceID raw, uint64_t reception,
                                    uint64_t revision, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_BIND, [&]() -> KirinoStatus {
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
  });
}

KirinoStatus kirino_dvr_resume_capture(KirinoDVR *d, KirinoSourceID raw, uint64_t reception,
                                       uint64_t revision, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_BIND, [&]() -> KirinoStatus {
    if (!d || !raw.value || !reception || !revision)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    if (d->finished)
      return d->reason == KIRINO_DVR_CANCELLED ? KIRINO_CANCELLED : KIRINO_END;
    if (d->raw_source.value != raw.value || d->reception_id != reception ||
        d->connection_revision != revision || (d->store && d->window.state != KIRINO_DVR_SEALED) ||
        d->prepared_entry)
      return KIRINO_INVALID_DATA;
    for (const auto &[id, job] : d->jobs) {
      (void)id;
      if (job->recording && !job->terminal)
        return KIRINO_INVALID_DATA;
    }
    if (d->framer)
      d->framer->clear();
    if (d->tlv_framer)
      d->tlv_framer->clear();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_feed(KirinoDVR *d, const uint8_t *bytes, size_t size, uint64_t offset,
                             KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_FEED, [&]() -> KirinoStatus {
    if (!d || (!bytes && size) || size > UINT64_MAX - offset)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    if (d->finished)
      return d->reason == KIRINO_DVR_CANCELLED ? KIRINO_CANCELLED : KIRINO_END;
    d->fed = d->fed || size;
    return kirino::dvr::boundary(
        [&] {
          d->feed({bytes, size}, offset);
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
        },
        detail);
  });
}

KirinoStatus kirino_dvr_finish(KirinoDVR *d, KirinoDVRReason reason,
                               KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_FINISH, [&]() -> KirinoStatus {
    if (!d || (reason != KIRINO_DVR_INPUT_ENDED && reason != KIRINO_DVR_INPUT_FAILED &&
               reason != KIRINO_DVR_FUTURE_LIMIT))
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    d->suspend_entry();
    return kirino::dvr::boundary(
        [&] {
          if (!d->finished) {
            if (!d->transport_identified && !d->prefix.empty())
              d->flush_prefix(true);
            if (d->transport == KIRINO_DVR_TRANSPORT_TS && d->framer)
              d->framer->feed({}, d->framer->next_offset(), true, *d);
            if (d->tlv_framer)
              d->tlv_framer->clear();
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
        },
        detail);
  });
}

void kirino_dvr_cancel(KirinoDVR *d) {
  if (!d)
    return;
  std::lock_guard lock(d->mutex);
  d->suspend_entry();
  if (!d->finished) {
    d->finished = true;
    d->reason = KIRINO_DVR_CANCELLED;
  }
  for (auto &[id, job] : d->jobs) {
    (void)id;
    job->cancel();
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

KirinoStatus kirino_dvr_reserve_bytes(KirinoDVR *d, size_t size, KirinoDVRBytes **out,
                                      KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RESERVE, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = nullptr;
    if (!d || size > SIZE_MAX - sizeof(KirinoDVRBytes))
      return KIRINO_INVALID_DATA;
    return kirino::dvr::boundary(
        [&] {
          auto lease = d->budget->reserve(size + sizeof(KirinoDVRBytes));
          *out = new KirinoDVRBytes{1, std::move(lease)};
          return KIRINO_OK;
        },
        detail);
  });
}

KirinoStatus kirino_dvr_restart_bound(KirinoDVR *d, KirinoSourceID raw, uint64_t reception,
                                      uint64_t revision, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RESTART, [&]() -> KirinoStatus {
    if (!d || !raw.value || !reception || !revision)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    if (d->reason == KIRINO_DVR_CANCELLED)
      return KIRINO_CANCELLED;
    if (d->reader_count || d->prepared_entry)
      return KIRINO_INVALID_DATA;
    for (const auto &[id, job] : d->jobs) {
      (void)id;
      if (job->recording && !job->terminal)
        return KIRINO_INVALID_DATA;
    }
    return d->reset(false, detail, raw, reception, revision);
  });
}

KirinoStatus kirino_dvr_clear(KirinoDVR *d, bool preserve_reception,
                              KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_CLEAR, [&]() -> KirinoStatus {
    if (!d)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    return d->clear(preserve_reception, detail);
  });
}

KirinoStatus kirino_dvr_resolve_source_position(KirinoDVR *d, const KirinoDVRSourcePosition *proof,
                                                KirinoDVRPositionResult *out,
                                                KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RESOLVE, [&]() -> KirinoStatus {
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
        (!normalized && source != d->raw_source.value) ||
        !proof->raw_observation.acquisition_epoch || proof->reception_id != d->reception_id ||
        proof->connection_revision != d->connection_revision) {
      out->reason = KIRINO_DVR_STALE_IDENTITY;
      return KIRINO_OK;
    }
    auto position = d->index->resolve(*proof, normalized, d->read_begin(), d->read_end());
    if (position) {
      out->reason = KIRINO_DVR_AVAILABLE;
      out->position = *position;
    }
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_live_edge(KirinoDVR *d, const KirinoDVRPlaybackSelection *selection,
                                  KirinoDVREdgeResult *out, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RETURN, [&]() -> KirinoStatus {
    if (!d || !selection || !out)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    return edge_locked(d, *selection, *out);
  });
}

KirinoStatus kirino_dvr_complete_catch_up(KirinoDVR *d, const KirinoDVRPlaybackSelection *selection,
                                          KirinoTime current, KirinoTime tolerance,
                                          KirinoDVREdgeResult *out,
                                          KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RETURN, [&]() -> KirinoStatus {
    if (!d || !selection || !out || !current.valid || current.timescale <= 0 || !tolerance.valid ||
        tolerance.timescale <= 0 || tolerance.value < 0 ||
        __int128(tolerance.value) * 2 > tolerance.timescale)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    auto status = edge_locked(d, *selection, *out);
    if (status != KIRINO_OK || out->reason != KIRINO_DVR_AVAILABLE)
      return status;
    // Compare exact differences against the tolerance before rounding progress.
    const auto begin = kirino::dvr::position_time(out->begin),
               edge = kirino::dvr::position_time(out->edge);
    const auto distance = [](KirinoTime x, KirinoTime y) {
      return std::pair{__int128(x.value) * y.timescale - __int128(y.value) * x.timescale,
                       int64_t(x.timescale) * y.timescale};
    };
    const auto [difference, scale] = distance(edge, current);
    constexpr int32_t progress_timescale = 90000;
    const auto ticks = difference * progress_timescale / scale;
    if (ticks < INT64_MIN || ticks > INT64_MAX) {
      out->reason = KIRINO_DVR_POSITION_UNAVAILABLE;
      return KIRINO_OK;
    }
    out->gap = {int64_t(ticks), progress_timescale, 0, true};
    const auto [before, begin_scale] = distance(begin, current);
    if (before * tolerance.timescale > __int128(tolerance.value) * begin_scale) {
      out->reason = KIRINO_DVR_POSITION_EVICTED;
      return KIRINO_OK;
    }
    const auto gap = difference * tolerance.timescale, bound = __int128(tolerance.value) * scale;
    if (gap < -bound) {
      out->reason = KIRINO_DVR_POSITION_UNAVAILABLE;
      return KIRINO_OK;
    }
    if (gap <= bound) {
      d->index->protect_window(false);
      d->window = {};
      d->reason = KIRINO_DVR_AVAILABLE;
      d->reopen_entry();
      out->completed = true;
    }
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_resume_rolling(KirinoDVR *d, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RETURN, [&]() -> KirinoStatus {
    if (!d)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    if (d->finished || d->window.state == KIRINO_DVR_SEALED)
      return KIRINO_END;
    if (d->index)
      d->index->protect_window(false);
    d->window = {};
    d->reason = d->store ? KIRINO_DVR_AVAILABLE : KIRINO_DVR_DISABLED;
    d->reopen_entry();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_snapshot(KirinoDVR *d, KirinoDVRSnapshot **out,
                                 KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_SNAPSHOT, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = nullptr;
    if (!d)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(d->mutex);
    return kirino::dvr::boundary(
        [&] {
          *out = d->snapshot(d->window).release();
          return KIRINO_OK;
        },
        detail);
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
                                 KirinoDVRPosition *out, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_POSITION, [&]() -> KirinoStatus {
    if (!s || !out || index >= s->view.range_count || !time.valid || time.timescale <= 0)
      return KIRINO_INVALID_DATA;
    const auto &range = s->ranges[index];
    if (time.epoch && time.epoch != range.begin.timeline_epoch)
      return KIRINO_INVALID_DATA;
    if (range.begin.transport == KIRINO_DVR_TRANSPORT_TLV) {
      const auto scale = range.begin.timescale;
      auto value = __int128(time.value) * scale;
      // Floor onto the range's timescale.
      value =
          value >= 0 ? value / time.timescale : -((-value + time.timescale - 1) / time.timescale);
      if (value < INT64_MIN || value > INT64_MAX)
        return KIRINO_INVALID_DATA;
      *out = range.begin;
      out->tlv.pts = int64_t(value);
      out->tlv.tlv_offset = UINT64_MAX;
      if (kirino::dvr::compare_time(kirino::dvr::position_time(*out),
                                    kirino::dvr::position_time(range.begin)) < 0 ||
          kirino::dvr::compare_time(kirino::dvr::position_time(*out),
                                    kirino::dvr::position_time(range.end)) >= 0) {
        *out = {};
        return KIRINO_INVALID_DATA;
      }
      out->index_revision = s->view.index_revision;
      return KIRINO_OK;
    }
    auto ticks = __int128(time.value) * 90000 / time.timescale;
    if (ticks < range.begin.ts.pts90k || ticks >= range.end.ts.pts90k)
      return KIRINO_INVALID_DATA;
    *out = range.begin;
    out->ts.pts90k = int64_t(ticks);
    out->ts.pes_offset = UINT64_MAX;
    out->index_revision = s->view.index_revision;
    return KIRINO_OK;
  });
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
