// SPDX-License-Identifier: MPL-2.0
#include "application_presentation.hpp"
#include "timing/mmt_clock_journal.hpp"
#include <algorithm>
#include <bit>

KirinoStatus KirinoMMTApplicationData::snapshot(KirinoMMTApplicationSnapshot **out) {
  std::lock_guard lock(mutex_);
  const auto bytes = sizeof(KirinoMMTApplicationSnapshot) + 64 + count_ * sizeof(Change);
  kirino::storage::RetainedLease lease(budget_, bytes);
  auto result = std::make_unique<KirinoMMTApplicationSnapshot>();
  result->lease = std::move(lease);
  result->budget = budget_;
  result->cursor = {id_, request_, observation_, sequence_};
  result->evicted_through = std::max(evicted_through_, lost_at_);
  result->status = status_;
  result->timing_limited = timing_limited_;
  result->processed_end = processed_end_;
  const auto resources = resources_->snapshot();
  const auto directories = resources_->directories();
  presentation_history_ = true;
  result->baseline = {
      {KIRINO_MMT_APPLICATION_ROUTE, sequence_, state(), nullptr, nullptr, nullptr,
       std::max(state_completion_, directories ? directories->completion_offset : 0)},
      table_,
      directories,
      layout_,
      nullptr,
      resources,
      references_,
      baseline_activation_,
      timing_,
      reference_timing_};
  result->history.reserve(count_);
  for (size_t i = 0; i < count_; ++i) {
    auto &entry = history_[(first_ + i) % history_limit_];
    if (!entry.resources && directories && entry.directories == directories)
      entry.resources = resources;
    result->history.push_back(entry);
  }
  *out = result.release();
  return KIRINO_OK;
}

KirinoStatus KirinoMMTApplicationSnapshot::resource(const KirinoMMTApplicationResourceScope &scope,
                                                    std::string_view path,
                                                    KirinoMMTApplicationResourceResult &out) const {
  auto status = kirino::mmt::read_resource_version(baseline.resources, scope, path, out);
  if (status != KIRINO_OK || out.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE)
    return status;
  for (const auto &entry : history) {
    status = kirino::mmt::read_resource_version(entry.resources, scope, path, out);
    if (status != KIRINO_OK || out.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE)
      return status;
  }
  return KIRINO_OK;
}

namespace {
bool same_observation(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

bool same_service(KirinoServiceID a, KirinoServiceID b) {
  return a.source.value == b.source.value && a.value == b.value;
}

bool same_signal(const KirinoMMTApplicationSignalReceipt &a,
                 const KirinoMMTApplicationSignalReceipt &b) {
  return same_observation(a.observation, b.observation) && same_service(a.service, b.service) &&
         a.route_generation == b.route_generation && a.incarnation == b.incarnation &&
         a.source_packet == b.source_packet && a.tag == b.tag && a.wire_version == b.wire_version &&
         a.completion_offset == b.completion_offset;
}

struct ActivationResult {
  std::optional<int64_t> upper;
  KirinoProjectionReason reason = KIRINO_PROJECTION_NO_UTC;
};

const kirino::timing::MMTClockReceipt *
latest_clock(const kirino::timing::MMTClockHistory &history) {
  const kirino::timing::MMTClockReceipt *latest = nullptr;
  for (const auto &n : history.ntp)
    if (!latest || n.offset > latest->offset)
      latest = &n;
  return latest;
}

ActivationResult window_bound(const kirino::mmt::ApplicationActivation::Window &window,
                              const kirino::timing::MMTClockReceipt &latest,
                              uint64_t source_offset) {
  if (!window.offset)
    return {{}, KIRINO_PROJECTION_NO_EVIDENCE};
  if (window.offset > source_offset)
    return {{}, KIRINO_PROJECTION_OUTSIDE_COVERAGE};
  if (window.interrupted || !window.after)
    return {};
  const auto &after = window.after->value;
  if (!after.qualified || !kirino::timing::same_clock_domain(after, latest))
    return {{}, KIRINO_PROJECTION_FOREIGN_SCOPE};
  if (!window.before && after.gap_serial)
    return {{}, KIRINO_PROJECTION_EVICTED};
  if (window.before) {
    const auto &before = window.before->value;
    if (!before.qualified || !kirino::timing::same_clock_domain(before, after) ||
        before.gap_serial != after.gap_serial || before.utc > after.utc)
      return {{}, KIRINO_PROJECTION_CONFLICT};
  }
  int64_t upper = 0;
  if (!kirino::timing::checked_add(after.utc, after.uncertainty_us, upper) ||
      !kirino::timing::checked_add(upper, 1, upper))
    return {{}, KIRINO_PROJECTION_NO_UTC};
  return {upper, KIRINO_PROJECTION_NO_REASON};
}

ActivationResult activation(const kirino::timing::MMTClockHistory &history,
                            const kirino::mmt::ApplicationActivation &time, uint64_t offset,
                            uint64_t source_offset) {
  if (!offset)
    return {{}, KIRINO_PROJECTION_NO_EVIDENCE};
  if (offset > source_offset)
    return {{}, KIRINO_PROJECTION_OUTSIDE_COVERAGE};
  const auto *latest = latest_clock(history);
  if (!latest || !latest->qualified)
    return {};
  auto result = window_bound(time.original, *latest, source_offset);
  if (result.upper)
    return result;
  if (time.recovery.offset) {
    const auto recovered = window_bound(time.recovery, *latest, source_offset);
    if (recovered.upper)
      return recovered;
    result = recovered;
  }
  if (!time.original.after && offset <= history.ntp_evicted_through)
    return {{}, KIRINO_PROJECTION_EVICTED};
  return result;
}

template <class Entry>
ActivationResult state_activation(const Entry &entry,
                                  const kirino::timing::MMTClockHistory &history,
                                  uint64_t source_offset) {
  const auto &state = entry.view.state;
  auto result = activation(history, entry.activation, entry.view.completion_offset, source_offset);
  if (!result.upper)
    return result;
  const auto include = [&](const kirino::mmt::ApplicationActivation &time, uint64_t offset) {
    if (!result.upper)
      return;
    auto next = activation(history, time, offset, source_offset);
    if (!next.upper)
      result = next;
    else
      result.upper = std::max(*result.upper, *next.upper);
  };
  if (state.has_route)
    include(entry.timing.route, state.route.completion_offset);
  if (state.has_ait)
    include(entry.timing.ait, state.receipt.completion_offset);
  if (state.layout)
    include(entry.timing.layout, state.layout->completion_offset);
  if (entry.directories)
    include(entry.timing.directory, entry.directories->completion_offset);
  return result;
}

void choose_layout(KirinoMMTApplicationProjection &result) {
  const auto *layout = result.view.application.layout;
  if (!layout || !result.evidence->mmt_binding)
    return;
  const auto &proof = *result.evidence;
  uint8_t number = 0, region = 0;
  bool found = false;
  for (const auto &r : proof.mmt_binding->configuration->data.presentation_regions) {
    if (r.mpu_sequence_number != proof.point.value.mmt.mpu_sequence)
      continue;
    if (found && (number != r.layout_number || region != r.region_number)) {
      result.view.layout_state = KIRINO_PROJECTION_AMBIGUOUS;
      return;
    }
    number = r.layout_number;
    region = r.region_number;
    found = true;
  }
  for (const auto &device : std::span(layout->devices, layout->device_count)) {
    if (device.layout_number != number || device.device_id != 0)
      continue;
    for (const auto &r : std::span(device.regions, device.region_count)) {
      if (r.region_number != region)
        continue;
      if (result.view.region) {
        result.view.layout_state = KIRINO_PROJECTION_AMBIGUOUS;
        result.view.device = nullptr;
        result.view.region = nullptr;
        return;
      }
      result.view.device = &device;
      result.view.region = &r;
      result.view.layout_state = KIRINO_PROJECTION_KNOWN;
    }
  }
}
} // namespace

KirinoMMTApplicationProjection::~KirinoMMTApplicationProjection() {
  kirino_mmt_application_snapshot_release(const_cast<KirinoMMTApplicationSnapshot *>(snapshot));
}

namespace kirino::mmt {
KirinoStatus project_application(const KirinoMMTApplicationSnapshot *snapshot,
                                 const KirinoClockPublication *clock, KirinoServiceID service,
                                 KirinoClockStamp stamp, KirinoMMTApplicationProjection **out) {
  storage::RetainedLease lease(snapshot->budget,
                               sizeof(KirinoMMTApplicationProjection) + 64 +
                                   snapshot->history.size() *
                                       sizeof(KirinoMMTApplicationProjectedChangeView) +
                                   10 * sizeof(KirinoMMTApplicationNPTReferenceView));
  auto result = std::make_unique<KirinoMMTApplicationProjection>();
  result->lease = std::move(lease);
  result->snapshot = snapshot;
  kirino_mmt_application_snapshot_retain(const_cast<KirinoMMTApplicationSnapshot *>(snapshot));
  auto &v = result->view;
  v.observation = snapshot->cursor.observation;
  v.service = service;
  v.native_epoch = stamp.native_epoch;
  v.presentation_epoch = stamp.presentation_epoch;
  v.presented = stamp.time;
  v.evicted_through = snapshot->evicted_through;
  v.reason = KIRINO_PROJECTION_NO_EVIDENCE;
  v.receiver_sequence = snapshot->cursor.sequence;
  const auto finish = [&] {
    *out = result.release();
    return KIRINO_OK;
  };
  if (snapshot->status != KIRINO_OK) {
    v.state = KIRINO_PROJECTION_STALE;
    v.reason = snapshot->status == KIRINO_LIMIT ? KIRINO_PROJECTION_LIMIT
                                                : KIRINO_PROJECTION_FOREIGN_SCOPE;
    return finish();
  }
  if (!stamp.evidence || !clock->mmt_history)
    return finish();
  const auto &e = *stamp.evidence;
  const auto &h = *clock->mmt_history;
  if (e.point.kind != KIRINO_TRANSPORT_MMT || !e.point.has_media_binding ||
      !same_observation(e.point.observation, v.observation) ||
      !same_observation(clock->observation, v.observation) ||
      !same_service(e.point.service, service) ||
      !same_service(snapshot->baseline.view.state.service, service) ||
      stamp.native_epoch != e.native_epoch || stamp.presentation_epoch != e.presentation_epoch ||
      stamp.time.epoch != e.native_epoch ||
      (clock->media_native_epoch && clock->media_native_epoch != e.native_epoch) ||
      (clock->media_scope_evidence &&
       (!same_observation(clock->media_scope_evidence->point.media_observation,
                          e.point.media_observation) ||
        clock->media_scope_evidence->native_epoch != e.native_epoch))) {
    v.state = KIRINO_PROJECTION_STALE;
    v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
    return finish();
  }
  const auto root = e.origin ? e.origin : e.shared_from_this();
  if (e.point.value.mmt.input_range.end > snapshot->processed_end) {
    v.reason = KIRINO_PROJECTION_OUTSIDE_COVERAGE;
    return finish();
  }
  if (std::find(h.points.begin(), h.points.end(), root) == h.points.end()) {
    v.state = KIRINO_PROJECTION_STALE;
    v.reason = KIRINO_PROJECTION_EVICTED;
    return finish();
  }
  int64_t requested = 0;
  if (!stamp.time.valid || stamp.time.timescale <= 0 ||
      !time::rescale_to_microseconds(stamp.time.value, {1, uint32_t(stamp.time.timescale)},
                                     requested) ||
      requested < e.begin_us || requested > e.end_us ||
      (e.end_us > e.begin_us && requested == e.end_us))
    return finish();
  result->evidence = e.shared_from_this();
  result->clocks = clock->mmt_history;
  const auto mapped = timing::project_mmt_clock(e, h, requested);
  v.state = mapped.state;
  v.reason = mapped.reason;
  v.utc_lower = mapped.utc_lower;
  v.utc_upper = mapped.utc_upper;
  v.source_offset = e.point.value.mmt.input_range.begin;
  if (mapped.state != KIRINO_PROJECTION_KNOWN)
    return finish();
  v.state = KIRINO_PROJECTION_UNKNOWN;
  v.reason = KIRINO_PROJECTION_NO_EVIDENCE;
  const auto &mapping = *std::get<std::shared_ptr<const timing::MMTClockRoot>>(e.source);
  KirinoProjectionReason blocked = KIRINO_PROJECTION_NO_EVIDENCE;
  const auto eligible = [&](const auto &entry) -> std::optional<int64_t> {
    const auto &change = entry.view;
    if (change.state.has_route &&
        (!context_matches(change.state.route.context, mapping.context) ||
         change.state.route.flow_generation != mapping.route_generation)) {
      blocked = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return {};
    }
    const auto time = state_activation(entry, h, v.source_offset);
    if (!time.upper) {
      blocked = time.reason;
      return {};
    }
    if (*time.upper > mapped.utc_lower.value) {
      blocked = KIRINO_PROJECTION_OUTSIDE_COVERAGE;
      return {};
    }
    return time.upper;
  };
  result->changes.reserve(snapshot->history.size());
  for (const auto &entry : snapshot->history) {
    const auto &change = entry.view;
    const auto upper = eligible(entry);
    if (!upper)
      continue;
    result->changes.push_back({change, timing::micros(*upper)});
  }
  std::sort(result->changes.begin(), result->changes.end(), [](const auto &a, const auto &b) {
    return a.activation_utc_upper.value < b.activation_utc_upper.value ||
           (a.activation_utc_upper.value == b.activation_utc_upper.value &&
            a.change.sequence < b.change.sequence);
  });
  for (const auto &entry : result->changes) {
    v.application = entry.change.state;
    v.state_sequence = entry.change.sequence;
    v.state = KIRINO_PROJECTION_KNOWN;
    v.reason = KIRINO_PROJECTION_NO_REASON;
    const auto original =
        std::find_if(snapshot->history.begin(), snapshot->history.end(),
                     [&](const auto &r) { return r.view.sequence == entry.change.sequence; });
    result->resources = original->resources;
  }
  const auto &baseline = snapshot->baseline;
  if (const auto upper = eligible(baseline)) {
    v.application = baseline.view.state;
    v.state_sequence = baseline.view.sequence;
    v.state = KIRINO_PROJECTION_KNOWN;
    v.reason = KIRINO_PROJECTION_NO_REASON;
    result->resources = baseline.resources;
  }
  decltype(&baseline) received_ait = nullptr;
  const auto consider_ait = [&](const auto &entry) {
    const auto &state = entry.view.state;
    if (!state.has_ait || !state.has_route || state.receipt.completion_offset > v.source_offset ||
        !context_matches(state.route.context, mapping.context) ||
        state.route.flow_generation != mapping.route_generation)
      return;
    if (!received_ait ||
        received_ait->view.state.receipt.ait_incarnation < state.receipt.ait_incarnation)
      received_ait = &entry;
  };
  consider_ait(baseline);
  for (const auto &entry : snapshot->history)
    consider_ait(entry);
  if (v.application.has_ait && received_ait &&
      v.application.receipt.ait_incarnation < received_ait->view.state.receipt.ait_incarnation) {
    // A received successor whose time is unproven cannot leave an older
    // application's permissions in force at this source position.
    (void)eligible(*received_ait);
    v.application = {};
    v.state_sequence = 0;
    result->resources.reset();
    result->changes.clear();
    v.state = KIRINO_PROJECTION_UNKNOWN;
    v.reason = blocked;
    if (snapshot->timing_limited)
      v.reason = KIRINO_PROJECTION_LIMIT;
    if (v.reason == KIRINO_PROJECTION_EVICTED)
      v.state = KIRINO_PROJECTION_STALE;
    return finish();
  }
  result->npt_references.reserve(10);
  std::array<uint64_t, 256> received_references{};
  const auto collect_references = [&](const auto &bank, const auto &times) {
    if (!bank)
      return;
    for (size_t i = 0; i < bank->values.size(); ++i) {
      const auto &node = bank->values[i];
      if (!node)
        continue;
      const auto &ref = node->reference;
      if (!v.application.has_route ||
          std::none_of(v.application.route.event_routes,
                       v.application.route.event_routes + v.application.route.event_route_count,
                       [&](const auto &route) {
                         return route.tag == ref.receipt.tag &&
                                route.packet == ref.receipt.source_packet;
                       }))
        continue;
      if (!same_observation(ref.receipt.observation, v.observation) ||
          !same_service(ref.receipt.service, service) ||
          !context_matches(ref.receipt.context, mapping.context) ||
          ref.receipt.route_generation != mapping.route_generation ||
          ref.receipt.completion_offset > v.source_offset)
        continue;
      received_references[ref.receipt.tag] =
          std::max(received_references[ref.receipt.tag], ref.receipt.incarnation);
      auto old = std::find_if(result->npt_references.begin(), result->npt_references.end(),
                              [&](const auto &r) { return r.receipt.tag == ref.receipt.tag; });
      if (old != result->npt_references.end() &&
          old->receipt.incarnation >= ref.receipt.incarnation)
        continue;
      const auto time = activation(h, times[i], ref.receipt.completion_offset, v.source_offset);
      if (!time.upper || *time.upper > mapped.utc_lower.value)
        continue;
      if (old == result->npt_references.end())
        result->npt_references.push_back(ref);
      else
        *old = ref;
    }
  };
  collect_references(baseline.references, baseline.reference_timing);
  for (const auto &entry : snapshot->history)
    collect_references(entry.references, entry.reference_timing);
  std::erase_if(result->npt_references, [&](const auto &old) {
    return old.receipt.incarnation < received_references[old.receipt.tag];
  });
  v.changes = result->changes.data();
  v.change_count = result->changes.size();
  if (v.state == KIRINO_PROJECTION_KNOWN) {
    if (!v.application.has_ait && snapshot->baseline.view.state.has_ait)
      v.reason = snapshot->timing_limited ? KIRINO_PROJECTION_LIMIT : blocked;
    choose_layout(*result);
  } else {
    v.reason = blocked;
    if (snapshot->timing_limited)
      v.reason = KIRINO_PROJECTION_LIMIT;
    if (v.reason == KIRINO_PROJECTION_EVICTED ||
        (v.reason == KIRINO_PROJECTION_NO_EVIDENCE && snapshot->evicted_through)) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_EVICTED;
    }
  }
  return finish();
}
} // namespace kirino::mmt

void KirinoMMTApplicationProjection::timing(const KirinoMMTApplicationSignalReceipt &receipt,
                                            bool has_reference, uint8_t tag,
                                            KirinoMMTApplicationEventTimingView &out) const {
  out = {};
  out.reason = KIRINO_PROJECTION_NO_EVIDENCE;
  if (view.state != KIRINO_PROJECTION_KNOWN || !evidence)
    return;
  const KirinoMMTApplicationProjectedChangeView *event = nullptr;
  for (const auto &entry : changes)
    if (entry.change.event && same_signal(entry.change.event->receipt, receipt))
      event = &entry;
  if (!event)
    return;
  const auto &wire = *event->change.event;
  out.support_status = wire.support_status;
  if (out.support_status != KIRINO_OK)
    return;
  out.target_utc_upper = event->activation_utc_upper;
  if (wire.time_mode == 2) {
    if (!has_reference)
      return;
    npt_time(tag, wire.time_value, out);
    return;
  }
  out.state = KIRINO_PROJECTION_KNOWN;
  out.reason = KIRINO_PROJECTION_NO_REASON;
  out.due = out.target_utc_upper.value <= view.utc_lower.value;
}

void KirinoMMTApplicationProjection::npt_time(uint8_t tag, uint64_t npt,
                                              KirinoMMTApplicationEventTimingView &out) const {
  out = {};
  out.reason = KIRINO_PROJECTION_NO_EVIDENCE;
  if (view.state != KIRINO_PROJECTION_KNOWN || !evidence)
    return;
  const KirinoMMTApplicationNPTReferenceView *reference = nullptr;
  for (const auto &entry : npt_references)
    if (entry.receipt.tag == tag)
      reference = &entry;
  if (!reference)
    return;
  out.support_status = reference->support_status;
  if (out.support_status != KIRINO_OK ||
      reference->leap_indicator != evidence->point.value.mmt.leap_indicator)
    return;
  const auto delta = std::bit_cast<int64_t>(npt - reference->npt);
  const int64_t era = reference->utc >> 63 ? 0 : 1;
  const __int128 fixed =
      __int128(reference->utc) + (__int128(era) << 64) + delta - (__int128(2208988800) << 32);
  const __int128 scaled = fixed * 1000000;
  const __int128 target = scaled / (__int128(1) << 32) + (scaled > 0 && (scaled & 0xffffffff) != 0);
  if (target > INT64_MAX || target < INT64_MIN) {
    out.support_status = KIRINO_UNSUPPORTED;
    return;
  }
  out.target_utc_upper = kirino::timing::micros(int64_t(target));
  out.state = KIRINO_PROJECTION_KNOWN;
  out.reason = KIRINO_PROJECTION_NO_REASON;
  out.due = out.target_utc_upper.value <= view.utc_lower.value;
}
