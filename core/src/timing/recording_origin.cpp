// SPDX-License-Identifier: MPL-2.0
#include "recording_origin.hpp"
#include "si/si_internal.hpp"
#include "timestamp_domain.hpp"
#include <algorithm>
#include <limits>
using namespace kirino::timing;
KirinoRecordingOrigin::~KirinoRecordingOrigin() = default;

std::unique_ptr<KirinoRecordingOrigin>
kirino::timing::copy_recording_origin(const KirinoRecordingOrigin &source,
                                      std::shared_ptr<analysis::Budget> budget, uint64_t revision) {
  auto result = std::make_unique<KirinoRecordingOrigin>();
  result->reservation = std::make_unique<analysis::Reservation>(
      std::move(budget),
      analysis::Usage{0, 0, sizeof(KirinoRecordingOrigin) + sizeof(analysis::Reservation), 1});
  result->view = source.view;
  result->view.revision = revision;
  result->transport_owner = source.transport_owner;
  result->mmt_head = source.mmt_head;
  result->anchor_utc = source.anchor_utc;
  result->anchor_utc_upper = source.anchor_utc_upper;
  result->established_lower = source.established_lower;
  result->established_upper = source.established_upper;
  result->assumed_anchor_utc = source.assumed_anchor_utc;
  result->assumed_anchor_utc_upper = source.assumed_anchor_utc_upper;
  result->assumed_anchor_offset = source.assumed_anchor_offset;
  result->assumed_anchor_continuity = source.assumed_anchor_continuity;
  return result;
}

RecordingOriginState::~RecordingOriginState() { kirino_recording_origin_release(publication_); }

void RecordingOriginState::initialize(KirinoObservationID id, KirinoServiceTransportView transport,
                                      std::shared_ptr<analysis::Budget> budget,
                                      AssumedContinuityPolicy policy) {
  policy_ = policy;
  view_.source = id.source;
  view_.transport = transport;
  transport_owner_.reset();
  mmt_head_.reset();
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
  // A later seed replaces an earlier one completely.
  anchor_.reset();
  assumed_anchor_.reset();
  candidate_.reset();
  candidate_interval_.reset();
  relation_.reset();
  revalidated_continuity_.reset();
  kirino_recording_origin_release(publication_);
  publication_ = nullptr;
  view_ = view;
  transport_owner_ = publication.transport_owner;
  mmt_head_ = publication.mmt_head;
  established_lower_ = publication.established_lower;
  established_upper_ = publication.established_upper;
  if (publication.anchor_utc.valid)
    anchor_ = UTCAnchorObservation{view.source,
                                   view.service,
                                   view.first_anchor_offset,
                                   publication.anchor_utc,
                                   publication.anchor_utc_upper,
                                   view.continuity_identity,
                                   view.head_coverage};
  if (publication.assumed_anchor_utc.valid)
    assumed_anchor_ = UTCAnchorObservation{view.source,
                                           view.service,
                                           publication.assumed_anchor_offset,
                                           publication.assumed_anchor_utc,
                                           publication.assumed_anchor_utc_upper,
                                           publication.assumed_anchor_continuity,
                                           false};
}

void RecordingOriginState::set_mmt_head(std::shared_ptr<const MMTOriginHeadCertificate> head) {
  if (mmt_head_ == head)
    return;
  mmt_head_ = std::move(head);
  changed();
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
  p->transport_owner = transport_owner_;
  p->mmt_head = mmt_head_;
  if (anchor_) {
    p->anchor_utc = anchor_->utc_lower;
    p->anchor_utc_upper = anchor_->utc_upper;
  }
  // A head-verified estimate is not carried by the assumed anchor it replaced.
  if (assumed_anchor_ && view_.reliability != KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED) {
    p->assumed_anchor_utc = assumed_anchor_->utc_lower;
    p->assumed_anchor_utc_upper = assumed_anchor_->utc_upper;
    p->assumed_anchor_offset = assumed_anchor_->physical_offset;
    p->assumed_anchor_continuity = assumed_anchor_->continuity_identity;
  }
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

// P = 2^33 / 90000 s = 858993459200 / 9 µs.
constexpr __int128 cycle_num = 858993459200, cycle_den = 9;

std::optional<std::pair<int64_t, int64_t>> shift_cycles(int64_t lo, int64_t hi, __int128 k) {
  const __int128 s = k * cycle_num,
                 lo_shift = s >= 0 ? s / cycle_den : -((-s + cycle_den - 1) / cycle_den);
  const __int128 hi_shift = s >= 0 ? (s + cycle_den - 1) / cycle_den : -((-s) / cycle_den);
  const __int128 a = lo + lo_shift, b = hi + hi_shift;
  if (a < INT64_MIN || b > INT64_MAX)
    return {};
  return std::pair{int64_t(a), int64_t(b)};
}

// Without a limit below P, take the cycle nearest the origin and require a non-negative elapsed
// time within any limit; this leaves elapsed times above P/2 unavailable. With such a limit, take the
// only cycle next to the nearest one whose elapsed range lies in [0, limit].
std::optional<std::pair<int64_t, int64_t>>
align_to_origin_cycle(int64_t lo, int64_t hi, int64_t origin, std::optional<int64_t> limit) {
  const __int128 mid = (__int128(lo) + hi) / 2, d = (__int128(origin) - mid) * cycle_den;
  const __int128 k0 =
      d >= 0 ? (d + cycle_num / 2) / cycle_num : -((-d + cycle_num / 2) / cycle_num);
  const auto fits = [&](const std::pair<int64_t, int64_t> &r) {
    return __int128(r.first) - origin >= 0 && (!limit || __int128(r.second) - origin <= *limit);
  };
  if (!limit || __int128(*limit) * cycle_den >= cycle_num) {
    const auto r = shift_cycles(lo, hi, k0);
    return r && fits(*r) ? r : std::nullopt;
  }
  std::optional<std::pair<int64_t, int64_t>> found;
  for (__int128 k = k0 - 1; k <= k0 + 1; ++k) {
    const auto r = shift_cycles(lo, hi, k);
    if (!r || !fits(*r))
      continue;
    if (found)
      return {};
    found = r;
  }
  return found;
}

// Without timestamp cycles the relation is taken as observed, under the same elapsed checks.
std::optional<std::pair<int64_t, int64_t>> align_to_origin(int64_t lo, int64_t hi, int64_t origin,
                                                           std::optional<int64_t> limit,
                                                           bool timestamp_cycle) {
  if (timestamp_cycle)
    return align_to_origin_cycle(lo, hi, origin, limit);
  if (__int128(lo) - origin < 0 || (limit && __int128(hi) - origin > *limit))
    return {};
  return std::pair{lo, hi};
}

bool same_service(KirinoServiceID a, KirinoServiceID b) {
  return !a.value || !b.value || (a.source.value == b.source.value && a.value == b.value);
}

struct AnchorBounds {
  int64_t lower, upper;
};

std::optional<AnchorBounds> anchor_bounds(const UTCAnchorObservation &o) {
  const auto lower = microseconds(o.utc_lower), upper = microseconds(o.utc_upper);
  if (!lower || !upper || *lower >= *upper || __int128(*upper) - *lower > INT64_MAX)
    return {};
  return AnchorBounds{*lower, *upper};
}

bool same_anchor(const UTCAnchorObservation &a, const UTCAnchorObservation &b) {
  const auto x = anchor_bounds(a), y = anchor_bounds(b);
  return a.physical_offset == b.physical_offset && x && y && x->lower == y->lower &&
         x->upper == y->upper;
}
} // namespace

bool RecordingOriginState::accepts_unanchored_anchor() const noexcept {
  if (view_.reliability == KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED)
    return false;
  return assumed_anchor_ ||
         (policy_.enabled && view_.media_origin.valid &&
          view_.reliability != KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED);
}

void RecordingOriginState::changed() noexcept {
  if (view_.revision != UINT64_MAX)
    ++view_.revision;
}

void RecordingOriginState::observe_service(KirinoServiceID service,
                                           KirinoServiceTransportView transport,
                                           std::shared_ptr<const void> owner) {
  if (view_.head_coverage || transport_owner_ || transport.kind != view_.transport.kind ||
      service.source.value != view_.source.value || !same_service(view_.service, service))
    return;
  view_.service = service;
  view_.transport = transport;
  transport_owner_ = std::move(owner);
  changed();
}

void RecordingOriginState::observe_mapping_conflict(bool conflicting) {
  if (!reservation_ || view_.estimated_utc.valid || !view_.media_origin.valid)
    return;
  const bool reported = view_.state == KIRINO_RECORDING_ORIGIN_PENDING &&
                        view_.reason == KIRINO_RECORDING_REASON_CONFLICT;
  if (conflicting == reported)
    return;
  view_.state = KIRINO_RECORDING_ORIGIN_PENDING;
  view_.reason = conflicting        ? KIRINO_RECORDING_REASON_CONFLICT
                 : view_.has_anchor ? KIRINO_RECORDING_REASON_MAPPING_PENDING
                                    : KIRINO_RECORDING_REASON_NO_UTC_ANCHOR;
  changed();
}

void RecordingOriginState::observe_head_media(const HeadMediaObservation &o) {
  if (!reservation_ || o.source.value != view_.source.value || !o.head_coverage ||
      o.transport.kind != view_.transport.kind || !same_service(view_.service, o.service) ||
      (o.transport.kind == KIRINO_TRANSPORT_TS && view_.transport.value.ts.service_id &&
       o.transport.value.ts.service_id != view_.transport.value.ts.service_id) ||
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
  view_.transport = o.transport;
  transport_owner_ = o.transport_owner;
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
    // Only a head-verified estimate keeps the interval it was established on.
    if (view_.reliability != KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED)
      view_.continuity_identity = o.continuity_identity;
    if (!view_.estimated_utc.valid) {
      view_.state = KIRINO_RECORDING_ORIGIN_PENDING;
      view_.reason = view_.has_anchor ? KIRINO_RECORDING_REASON_MAPPING_PENDING
                                      : KIRINO_RECORDING_REASON_NO_UTC_ANCHOR;
    }
  }
  changed();
  resolve();
}

void RecordingOriginState::observe_utc_anchor(const UTCAnchorObservation &o) {
  const auto bounds = anchor_bounds(o);
  if (!reservation_ || o.source.value != view_.source.value ||
      !same_service(view_.service, o.service) || !bounds)
    return;
  if (view_.has_anchor) {
    if (anchor_ && o.physical_offset == view_.first_anchor_offset && same_anchor(o, *anchor_))
      revalidated_continuity_ = o.continuity_identity;
    if (o.head_coverage)
      return;
  }
  if (!o.head_coverage) {
    if (!accepts_unanchored_anchor())
      return;
    if (assumed_anchor_ && same_anchor(o, *assumed_anchor_)) {
      candidate_interval_ = o.continuity_identity;
      candidate_ = o;
    } else if (candidate_interval_ != o.continuity_identity) {
      candidate_interval_ = o.continuity_identity;
      candidate_ = o;
    }
    return;
  }
  view_.service = o.service;
  anchor_ = o;
  view_.has_anchor = true;
  view_.first_anchor_offset = o.physical_offset;
  view_.anchor_resolution =
      o.resolution.valid ? o.resolution : time_us(bounds->upper - bounds->lower);
  if (!view_.estimated_utc
           .valid) { // An assumed estimate stays published until the head replaces it.
    view_.state = KIRINO_RECORDING_ORIGIN_PENDING;
    view_.reason = view_.media_origin.valid ? KIRINO_RECORDING_REASON_MAPPING_PENDING
                                            : KIRINO_RECORDING_REASON_ORIGIN_PENDING;
  }
  changed();
  resolve();
}

void RecordingOriginState::observe_clock_relation(const ClockRelation &o) {
  if (candidate_ && view_.reliability != KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED &&
      o.source.value == view_.source.value && same_service(view_.service, o.service) &&
      o.physical_offset == candidate_->physical_offset &&
      o.continuity_identity == candidate_->continuity_identity) {
    resolve_assumed(o);
    return;
  }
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
  candidate_.reset();
  candidate_interval_.reset();
  if (view_.reason == reason && !view_.lower_utc.valid)
    return;
  revalidated_continuity_.reset();
  relation_.reset();
  // A contradiction keeps its CONFLICT reason; a later loss adds nothing.
  if (view_.reliability == KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED)
    return;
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
  if (view_.estimated_utc.valid &&
      view_.reliability == KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED) {
    const auto utc = anchor_ ? anchor_bounds(*anchor_) : std::nullopt;
    const auto lo = microseconds(relation_->lower), hi = microseconds(relation_->upper),
               origin = microseconds(view_.media_origin);
    const bool same_bounds = utc && lo && hi && origin && established_lower_.valid &&
                             established_upper_.valid &&
                             __int128(utc->lower) - *hi + *origin == established_lower_.value &&
                             __int128(utc->upper) - *lo + *origin == established_upper_.value;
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
  const auto utc = anchor_bounds(*anchor_);
  const auto lo = microseconds(relation_->lower), hi = microseconds(relation_->upper),
             origin = microseconds(view_.media_origin);
  if (!utc || !lo || !hi || !origin)
    return;
  const __int128 lower = __int128(utc->lower) - *hi + *origin;
  const __int128 upper = __int128(utc->upper) - *lo + *origin;
  const __int128 middle = lower + (upper - lower) / 2;
  if (*lo > *hi || lower >= upper || lower < INT64_MIN || upper > INT64_MAX || middle < INT64_MIN ||
      middle > INT64_MAX) {
    // Any estimate here is assumed or contradicted; a malformed head observation does not contradict it.
    if (view_.estimated_utc.valid) {
      relation_.reset();
      return;
    }
    lose_continuity(KIRINO_RECORDING_REASON_CONFLICT);
    return;
  }
  const auto previous = view_;
  const auto previous_lower = established_lower_, previous_upper = established_upper_;
  const auto previous_assumed = assumed_anchor_, previous_candidate = candidate_;
  const auto previous_interval = candidate_interval_;
  view_.lower_utc = time_us(int64_t(lower));
  view_.upper_utc = time_us(int64_t(upper));
  view_.estimated_utc = time_us(int64_t(middle));
  view_.state = KIRINO_RECORDING_ORIGIN_ESTIMATED;
  view_.precision = KIRINO_RECORDING_PRECISION_BOUNDED;
  view_.reliability = KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED;
  view_.reason = KIRINO_RECORDING_REASON_NONE;
  changed();
  // The cached publication must already carry the head evidence, not the replaced assumed one.
  established_lower_ = view_.lower_utc;
  established_upper_ = view_.upper_utc;
  assumed_anchor_.reset();
  candidate_.reset();
  candidate_interval_.reset();
  try {
    auto *p = publication();
    kirino_recording_origin_release(p);
  } catch (const analysis::Limit &) {
    view_ = previous;
    view_.reason = KIRINO_RECORDING_REASON_LIMIT;
    established_lower_ = previous_lower;
    established_upper_ = previous_upper;
    assumed_anchor_ = previous_assumed;
    candidate_ = previous_candidate;
    candidate_interval_ = previous_interval;
    changed();
  }
}

void RecordingOriginState::resolve_assumed(const ClockRelation &o) {
  const auto anchor = *candidate_;
  candidate_.reset();
  const auto utc = anchor_bounds(anchor);
  const auto lo = microseconds(o.lower), hi = microseconds(o.upper),
             origin = microseconds(view_.media_origin);
  if (!reservation_ || !utc || !lo || !hi || !origin || *lo > *hi)
    return;
  const auto limit =
      policy_.elapsed_limit.valid ? microseconds(policy_.elapsed_limit) : std::nullopt;
  if (policy_.elapsed_limit.valid && !limit)
    return;
  const auto aligned = align_to_origin(*lo, *hi, *origin, limit, policy_.timestamp_cycle);
  if (!aligned)
    return;
  if (view_.estimated_utc.valid &&
      view_.reliability != KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED)
    return;
  const __int128 lower = __int128(utc->lower) - aligned->second + *origin;
  const __int128 upper = __int128(utc->upper) - aligned->first + *origin;
  const __int128 middle = lower + (upper - lower) / 2;
  if (view_.estimated_utc.valid) {
    // Compare with the range the estimate was established on, not the published bounds.
    if (!established_lower_.valid || !established_upper_.valid)
      return;
    if (upper <= established_lower_.value || lower >= established_upper_.value) {
      view_.lower_utc = {};
      view_.upper_utc = {};
      view_.precision = KIRINO_RECORDING_PRECISION_DEGRADED;
      view_.reason = KIRINO_RECORDING_REASON_CONFLICT;
      view_.reliability = KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED;
      changed();
    } else if (assumed_anchor_ && same_anchor(anchor, *assumed_anchor_) &&
               lower == established_lower_.value && upper == established_upper_.value &&
               (!view_.lower_utc.valid || view_.precision != KIRINO_RECORDING_PRECISION_BOUNDED)) {
      view_.lower_utc = established_lower_;
      view_.upper_utc = established_upper_;
      view_.precision = KIRINO_RECORDING_PRECISION_BOUNDED;
      view_.reason = KIRINO_RECORDING_REASON_NONE;
      changed();
    }
    return;
  }
  if (lower >= upper || lower < INT64_MIN || upper > INT64_MAX || middle < INT64_MIN ||
      middle > INT64_MAX)
    return;
  const auto previous = view_;
  const auto previous_lower = established_lower_, previous_upper = established_upper_;
  const auto previous_assumed = assumed_anchor_;
  view_.lower_utc = time_us(int64_t(lower));
  view_.upper_utc = time_us(int64_t(upper));
  view_.estimated_utc = time_us(int64_t(middle));
  view_.state = KIRINO_RECORDING_ORIGIN_ESTIMATED;
  view_.precision = KIRINO_RECORDING_PRECISION_BOUNDED;
  view_.reliability = KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED;
  view_.reason = KIRINO_RECORDING_REASON_NONE;
  changed();
  // The cached publication must already carry the assumed anchor and its range.
  assumed_anchor_ = anchor;
  established_lower_ = view_.lower_utc;
  established_upper_ = view_.upper_utc;
  try {
    auto *p = publication();
    kirino_recording_origin_release(p);
  } catch (const analysis::Limit &) {
    view_ = previous;
    view_.reason = KIRINO_RECORDING_REASON_LIMIT;
    candidate_interval_.reset();
    established_lower_ = previous_lower;
    established_upper_ = previous_upper;
    assumed_anchor_ = previous_assumed;
    changed();
  }
}
