// SPDX-License-Identifier: MPL-2.0
#include "recording_origin.hpp"
#include "si/si_internal.hpp"
#include "timestamp_domain.hpp"
#include <algorithm>
#include <limits>
using namespace kirino::timing;
KirinoRecordingOrigin::~KirinoRecordingOrigin() = default;

RecordingOriginState::~RecordingOriginState() { kirino_recording_origin_release(publication_); }

void RecordingOriginState::initialize(KirinoObservationID id, uint16_t service,
                                      std::shared_ptr<analysis::Budget> budget) {
  view_.source = id.source;
  view_.transport.kind = KIRINO_TRANSPORT_TS;
  view_.transport.value.ts.service_id = service;
  view_.origin_identity = id.acquisition_epoch;
  view_.continuity_identity = (id.acquisition_epoch << 32) | 1;
  budget_ = std::move(budget);
  try {
    reservation_ = std::make_unique<analysis::Reservation>(
        budget_, analysis::Usage{0, sizeof(*this), sizeof(*this), 0});
  } catch (const analysis::Limit &) {
    view_.state = KIRINO_RECORDING_ORIGIN_UNAVAILABLE;
    view_.reason = KIRINO_RECORDING_REASON_LIMIT;
  }
}

void RecordingOriginState::seed(const KirinoRecordingOrigin &publication) {
  const auto &view = publication.view;
  kirino_recording_origin_release(publication_);
  publication_ = nullptr;
  view_ = view;
  established_lower_ = publication.established_lower;
  established_upper_ = publication.established_upper;
  if (publication.anchor_utc.valid)
    anchor_ = TOTObservation{view.source,
                             view.service,
                             view.first_anchor_offset,
                             publication.anchor_utc,
                             view.continuity_identity,
                             view.head_coverage};
}

KirinoRecordingOrigin *RecordingOriginState::publication() {
  if (publication_ && publication_->view.revision == view_.revision) {
    kirino_recording_origin_retain(publication_);
    return publication_;
  }
  kirino_recording_origin_release(publication_);
  publication_ = nullptr;
  auto p = std::make_unique<KirinoRecordingOrigin>();
  p->reservation = std::make_unique<analysis::Reservation>(
      budget_,
      analysis::Usage{0, 0, sizeof(KirinoRecordingOrigin) + sizeof(analysis::Reservation), 1});
  p->view = view_;
  p->anchor_utc = anchor_ ? anchor_->utc : KirinoTime{};
  p->established_lower = established_lower_.valid ? established_lower_ : view_.lower_utc;
  p->established_upper = established_upper_.valid ? established_upper_ : view_.upper_utc;
  publication_ = p.release();
  kirino_recording_origin_retain(publication_);
  return publication_;
}

namespace {
std::optional<int64_t> microseconds(KirinoTime t) {
  int64_t us = 0;
  if (!t.valid || t.timescale <= 0 || t.epoch ||
      !kirino::time::rescale_to_microseconds(t.value, {1, uint32_t(t.timescale)}, us))
    return {};
  return us;
}

KirinoTime time_us(int64_t us) { return {us, 1000000, 0, true}; }

bool same_service(KirinoServiceID a, KirinoServiceID b) {
  return !a.value || !b.value || (a.source.value == b.source.value && a.value == b.value);
}
} // namespace

void RecordingOriginState::changed() noexcept {
  if (view_.revision != UINT64_MAX)
    ++view_.revision;
}

void RecordingOriginState::observe_head_media(const HeadMediaObservation &o) {
  if (!reservation_ || o.source.value != view_.source.value || !o.head_coverage ||
      !same_service(view_.service, o.service) ||
      (view_.transport.value.ts.service_id &&
       o.ts_service_id != view_.transport.value.ts.service_id) ||
      !o.component_count || o.component_count > 256 || !microseconds(o.time))
    return;
  if (!head_) {
    try {
      auto head = std::make_unique<HeadComponents>();
      head->reservation = std::make_unique<analysis::Reservation>(
          budget_, analysis::Usage{0, sizeof(HeadComponents), sizeof(HeadComponents), 0});
      head_ = std::move(head);
    } catch (const analysis::Limit &) {
      lose_continuity(KIRINO_RECORDING_REASON_LIMIT);
      return;
    }
  }
  if (head_->continuity != o.continuity_identity) {
    head_->continuity = o.continuity_identity;
    head_->count = 0;
    head_->complete = false;
  }
  if (head_->complete)
    return;
  auto &components_ = head_->values;
  auto &component_count_ = head_->count;
  view_.service = o.service;
  view_.transport.value.ts = {o.ts_transport_stream_id, o.ts_service_id};
  view_.head_coverage = true;
  auto found =
      std::find_if(components_.begin(), components_.begin() + component_count_, [&](const auto &c) {
        return c.track.source.value == o.track.source.value && c.track.value == o.track.value;
      });
  if (found == components_.begin() + component_count_) {
    if (component_count_ == components_.size())
      return;
    components_[component_count_++] = {o.track, o.time};
  }
  if (!view_.media_origin.valid) {
    view_.state = KIRINO_RECORDING_ORIGIN_PENDING;
    view_.reason = KIRINO_RECORDING_REASON_ORIGIN_PENDING;
  }
  if (component_count_ == o.component_count) {
    int64_t first = INT64_MAX;
    for (size_t i = 0; i < component_count_; ++i)
      first = std::min(first, *microseconds(components_[i].time));
    head_->complete = true;
    if (view_.media_origin.valid && microseconds(view_.media_origin) != first) {
      lose_continuity(KIRINO_RECORDING_REASON_CONFLICT);
      return;
    }
    view_.media_origin = time_us(first);
    if (!view_.estimated_utc.valid) {
      view_.continuity_identity = o.continuity_identity;
      view_.state = KIRINO_RECORDING_ORIGIN_PENDING;
      view_.reason = view_.has_anchor ? KIRINO_RECORDING_REASON_MAPPING_PENDING
                                      : KIRINO_RECORDING_REASON_NO_UTC_ANCHOR;
    }
  }
  changed();
  resolve();
}

void RecordingOriginState::observe_tot(const TOTObservation &o) {
  if (!reservation_ || o.source.value != view_.source.value ||
      !same_service(view_.service, o.service) || !microseconds(o.utc))
    return;
  if (view_.has_anchor) {
    if (anchor_ && o.physical_offset == view_.first_anchor_offset &&
        microseconds(o.utc) == microseconds(anchor_->utc))
      revalidated_continuity_ = o.continuity_identity;
    return;
  }
  if (!o.head_coverage)
    return;
  view_.service = o.service;
  anchor_ = o;
  view_.has_anchor = true;
  view_.first_anchor_offset = o.physical_offset;
  view_.anchor_resolution = {1, 1, 0, true};
  view_.state = KIRINO_RECORDING_ORIGIN_PENDING;
  view_.reason = view_.media_origin.valid ? KIRINO_RECORDING_REASON_MAPPING_PENDING
                                          : KIRINO_RECORDING_REASON_ORIGIN_PENDING;
  changed();
  resolve();
}

void RecordingOriginState::observe_clock_relation(const ClockRelation &o) {
  if (o.source.value != view_.source.value || !same_service(view_.service, o.service) ||
      !view_.has_anchor || o.physical_offset != view_.first_anchor_offset)
    return;
  if (anchor_ && o.continuity_identity != anchor_->continuity_identity &&
      revalidated_continuity_ != o.continuity_identity)
    return;
  // A seed can restore only its original interval; a new seek interval cannot.
  if (!anchor_ && o.continuity_identity != view_.continuity_identity)
    return;
  relation_ = o;
  resolve();
}

void RecordingOriginState::lose_continuity(KirinoRecordingOriginReason reason) {
  if (view_.reason == reason && !view_.lower_utc.valid)
    return;
  revalidated_continuity_.reset();
  relation_.reset();
  view_.lower_utc = {};
  view_.upper_utc = {};
  view_.reason = reason;
  if (view_.estimated_utc.valid) {
    view_.state = KIRINO_RECORDING_ORIGIN_ESTIMATED;
    view_.precision = KIRINO_RECORDING_PRECISION_DEGRADED;
  } else {
    view_.state = KIRINO_RECORDING_ORIGIN_UNAVAILABLE;
    view_.precision = KIRINO_RECORDING_PRECISION_UNKNOWN;
    // Neither a later first PTS nor a later TOT proves the missing head.
    if (!view_.media_origin.valid)
      head_.reset();
  }
  changed();
}

void RecordingOriginState::resolve() {
  if (!relation_ || !view_.media_origin.valid)
    return;
  if (view_.estimated_utc.valid) {
    const auto utc = anchor_ ? microseconds(anchor_->utc) : std::nullopt;
    const auto lo = microseconds(relation_->lower), hi = microseconds(relation_->upper),
               origin = microseconds(view_.media_origin);
    const bool same_bounds = utc && lo && hi && origin && established_lower_.valid &&
                             established_upper_.valid &&
                             __int128(*utc) - *hi + *origin == established_lower_.value &&
                             __int128(*utc) + 1000000 - *lo + *origin == established_upper_.value;
    if (same_bounds &&
        (!view_.lower_utc.valid || view_.precision != KIRINO_RECORDING_PRECISION_BOUNDED)) {
      view_.lower_utc = established_lower_;
      view_.upper_utc = established_upper_;
      view_.precision = KIRINO_RECORDING_PRECISION_BOUNDED;
      view_.reason = KIRINO_RECORDING_REASON_NONE;
      changed();
    }
    return;
  }
  if (!anchor_ || (anchor_->continuity_identity != view_.continuity_identity &&
                   revalidated_continuity_ != view_.continuity_identity))
    return;
  auto utc = microseconds(anchor_->utc), lo = microseconds(relation_->lower),
       hi = microseconds(relation_->upper), origin = microseconds(view_.media_origin);
  if (!utc || !lo || !hi || !origin)
    return;
  const __int128 lower = __int128(*utc) - *hi + *origin;
  const __int128 upper = __int128(*utc) + 1000000 - *lo + *origin;
  const __int128 middle = lower + (upper - lower) / 2;
  if (*lo > *hi || lower >= upper || lower < INT64_MIN || upper > INT64_MAX || middle < INT64_MIN ||
      middle > INT64_MAX) {
    lose_continuity(KIRINO_RECORDING_REASON_CONFLICT);
    return;
  }
  const auto previous = view_;
  view_.lower_utc = time_us(int64_t(lower));
  view_.upper_utc = time_us(int64_t(upper));
  view_.estimated_utc = time_us(int64_t(middle));
  view_.state = KIRINO_RECORDING_ORIGIN_ESTIMATED;
  view_.precision = KIRINO_RECORDING_PRECISION_BOUNDED;
  view_.reliability = KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED;
  view_.reason = KIRINO_RECORDING_REASON_NONE;
  changed();
  try {
    auto *p = publication();
    kirino_recording_origin_release(p);
    established_lower_ = view_.lower_utc;
    established_upper_ = view_.upper_utc;
  } catch (const analysis::Limit &) {
    view_ = previous;
    view_.reason = KIRINO_RECORDING_REASON_LIMIT;
    changed();
  }
}
