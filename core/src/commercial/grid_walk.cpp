// SPDX-License-Identifier: MPL-2.0
#include "commercial/grid_walk.hpp"
#include "commercial/silence.hpp"
#include <algorithm>
#include <cstdlib>
#include <map>

namespace kirino::commercial {
namespace {
using Kind = ProbeOutcome::Kind;
constexpr int64_t kStepUs = 15'000'000;
constexpr size_t kMaxEndMarkerCandidates = 4;

class Walker {
public:
  Walker(int64_t position_us, const Probe &probe, const WalkOptions &options)
      : position_us_(position_us), probe_(probe), options_(options) {}

  WalkResult run(std::span<const int64_t> anchors_us) {
    anchors_ = anchors_us;
    walked_ = anchors_us.first(std::min(anchors_us.size(), options_.max_walked_anchors));
    for (int64_t anchor : walked_) {
      ended_seen_ = false;
      walk_from(anchor);
      if (stop_)
        break;
      if (options_.effort == SearchEffort::economical && end_)
        break;
    }
    auto confirmed = confirm_earlier_end();
    if (!confirmed)
      confirmed = confirm_observed_end();
    WalkResult result;
    if (!stop_ && !ended_seen_ && !confirmation_failed_ && !confirmed && end_) {
      if (auto fade = trailing_fade()) {
        const auto marker = check_marker(end_->time_us, ProbeCheck::fresh_end_marker, true);
        if (marker.kind == Kind::located && !marker.confirmed_end_us)
          confirmed = fade;
      } else {
        result.short_spot = end_->short_spot;
      }
    }
    result.reason = stop_         ? *stop_
                    : ended_seen_ ? WalkReason::source_ended
                                  : WalkReason::grid_ended;
    if (stop_ != WalkReason::source_changed && stop_ != WalkReason::cancelled) {
      result.end_us = confirmed;
      if (!confirmed && end_)
        result.end_us = end_->time_us;
    }
    return result;
  }

private:
  enum class Step { hit, miss, unlocated, stopped };

  struct EndCandidate {
    int64_t time_us;
    std::optional<int64_t> confirmation_us;
    int64_t regular_duration_us;
    ShortSpot short_spot = ShortSpot::none;
  };

  Step probe(ProbePoint point, ProbeSilence &hit) {
    const int64_t target = point.time_us;
    auto found = grid_probes_.find(target);
    if (found == grid_probes_.end())
      found = grid_probes_.emplace(target, probe_(point)).first;
    const ProbeOutcome &o = found->second;
    switch (o.kind) {
    case Kind::budget_exhausted:
      stop_ = WalkReason::budget_exhausted;
      return Step::stopped;
    case Kind::failed:
      stop_ = WalkReason::read_failed;
      return Step::stopped;
    case Kind::source_changed:
      stop_ = WalkReason::source_changed;
      return Step::stopped;
    case Kind::cancelled:
      stop_ = WalkReason::cancelled;
      return Step::stopped;
    case Kind::ended:
      ended_seen_ = true;
      return Step::miss;
    case Kind::unlocated:
      return Step::unlocated;
    case Kind::located:
      break;
    }
    const ProbeSilence *best = nullptr;
    for (const auto &silence : o.silences) {
      if (point.check == ProbeCheck::scene && silence.duration_us < kSceneSilenceLimitUs &&
          silence.continuous_scene)
        continue;
      const int64_t center = silence.center_us;
      if (std::llabs(center - target) <= kGridHitUs &&
          (!best || std::llabs(center - target) < std::llabs(best->center_us - target)))
        best = &silence;
    }
    if (!best)
      return Step::miss;
    hit = *best;
    return Step::hit;
  }

  void walk_from(int64_t anchor) {
    bool found_forward_silence = false;
    int64_t previous_duration = 0;
    for (;;) {
      bool unlocated = false;
      ProbeSilence hit{};
      int64_t step_us = 0;
      for (int64_t offset : {2 * kStepUs, kStepUs}) {
        const bool fade =
            offset == 2 * kStepUs && end_ && end_->time_us == anchor && end_->regular_duration_us;
        Step s = probe({anchor + offset, fade ? ProbeCheck::fade : ProbeCheck::silence}, hit);
        if (s == Step::stopped)
          return;
        if (s == Step::hit) {
          // A fade into programme audio can make a long pause look like
          // one more spot. When its centre is late, compare both starts.
          const auto late = hit.center_us - (anchor + offset);
          if (previous_duration && hit.duration_us >= 2'000'000 && late > kTightGridHitUs &&
              std::llabs(late - (hit.duration_us - previous_duration) / 2) > kTightGridHitUs)
            continue;
          step_us = offset;
          break;
        }
        unlocated |= s == Step::unlocated;
      }
      if (!step_us && (unlocated || options_.effort == SearchEffort::thorough)) {
        for (int64_t offset : {4 * kStepUs, 3 * kStepUs}) {
          const auto check = found_forward_silence ? ProbeCheck::scene : ProbeCheck::silence;
          Step s = probe({anchor + offset, check}, hit);
          if (s == Step::stopped)
            return;
          if (s == Step::hit) {
            step_us = offset;
            break;
          }
        }
      } else if (!step_us && !ended_seen_ && !found_forward_silence && anchors_.size() == 1 &&
                 anchor == anchors_.front() && position_us_ >= anchor &&
                 __int128(position_us_) - anchor < kStepUs) {
        try_long_opening(anchor);
        return;
      }
      if (!step_us || hit.center_us <= anchor)
        return;
      if (hit.center_us > position_us_) {
        const bool regular = step_us <= 2 * kStepUs && hit.reliable_audio &&
                             hit.duration_us >= kSceneSilenceLimitUs &&
                             std::llabs(hit.center_us - (anchor + step_us)) <= kTightGridHitUs;
        ShortSpot check = ShortSpot::none;
        if (regular && previous_duration)
          check = ShortSpot::sequence;
        else if (regular && !found_forward_silence && anchors_.size() >= 2)
          check = ShortSpot::pair;
        remember_end(anchor, step_us, hit, found_forward_silence, check);
        previous_duration = regular ? hit.duration_us : 0;
        found_forward_silence = true;
      }
      anchor = hit.center_us;
    }
  }

  // Only after two located misses from a lone, recent anchor. The 45 s
  // check rules out a later break starting inside the proposed jump.
  void try_long_opening(int64_t anchor) {
    if (anchor > INT64_MAX - 13 * kStepUs)
      return;
    auto regular = [&](int64_t from, int64_t step, int64_t expected, ProbeSilence &hit) {
      const auto target = from + step;
      return probe({target, ProbeCheck::extension}, hit) == Step::hit && hit.reliable_audio &&
             hit.duration_us >= kSceneSilenceLimitUs &&
             std::llabs(hit.center_us - target) <= kTightGridHitUs &&
             std::llabs(hit.center_us - expected) <= kTightGridHitUs;
    };
    ProbeSilence first{}, hit{}, midpoint{};
    int64_t expected = anchor + 6 * kStepUs;
    if (!regular(anchor, 4 * kStepUs, anchor + 4 * kStepUs, first) ||
        !regular(first.center_us, 2 * kStepUs, expected, hit) ||
        probe({anchor + 3 * kStepUs, ProbeCheck::extension, true}, midpoint) != Step::miss ||
        ended_seen_)
      return;
    int64_t previous = first.center_us;
    for (;;) {
      const auto marker = check_marker(previous, ProbeCheck::fresh_end_marker, true);
      if (marker.kind != Kind::located)
        return;
      if (marker.confirmed_end_us) {
        end_ = EndCandidate{*marker.confirmed_end_us, {}, 0};
        return;
      }
      previous = hit.center_us;
      end_ = EndCandidate{previous, {}, 0};
      bool found = false;
      for (int64_t step : {2 * kStepUs, kStepUs}) {
        if (expected > anchor + 12 * kStepUs - step)
          continue;
        if (regular(previous, step, expected + step, hit)) {
          expected += step;
          found = true;
          break;
        }
        if (stop_)
          return;
      }
      if (!found)
        return;
    }
  }

  // Dialogue pauses within one spot can line up once by chance. An isolated
  // 45-second jump also misses both intermediate grid points. Look for an
  // earlier matching interval before relying on either as the only evidence.
  bool needs_support(int64_t anchor, int64_t step_us, ProbeSilence hit) const {
    const bool short_step = step_us == kStepUs && hit.duration_us < kSceneSilenceLimitUs;
    if (!short_step && hit.duration_us >= kShortSilenceUs && step_us != 3 * kStepUs)
      return false;
    // With competing anchors, even a close 15 s match can be a dialogue
    // pause too short to qualify for a break notification.
    const bool weak_step =
        short_step && (hit.duration_us < kShortSilenceUs ||
                       std::llabs(hit.center_us - (anchor + step_us)) > kTightGridHitUs);
    for (int64_t other : anchors_) {
      const auto distance = __int128(anchor) - other;
      for (int64_t interval : {kStepUs, 2 * kStepUs})
        if (distance - interval >= -kGridHitUs && distance - interval <= kGridHitUs)
          return false;
    }
    bool ambiguous = false;
    for (int64_t other : walked_) {
      const auto distance = __int128(anchor) - other;
      if (distance >= -kDuplicateUs && distance <= kDuplicateUs)
        continue;
      if (weak_step || (distance >= -kStepUs && distance <= kStepUs))
        ambiguous = true;
    }
    return ambiguous || step_us == 3 * kStepUs;
  }

  void remember_end(int64_t anchor, int64_t step_us, ProbeSilence hit, bool found_forward_silence,
                    ShortSpot check) {
    // Keep an extra candidate for a potential extension and one more
    // to tell when even that check would leave an intervening gap.
    if (confirmation_candidates_.size() < kMaxEndMarkerCandidates + 2 &&
        std::none_of(
            confirmation_candidates_.begin(), confirmation_candidates_.end(),
            [&](int64_t time) { return std::llabs(time - hit.center_us) <= kDuplicateUs; }))
      confirmation_candidates_.push_back(hit.center_us);
    if (!found_forward_silence && needs_support(anchor, step_us, hit))
      return;
    std::optional<int64_t> confirmation;
    if (step_us == kStepUs && found_forward_silence && hit.duration_us < kShortSilenceUs)
      confirmation = anchor;
    else if (step_us == 2 * kStepUs &&
             std::llabs(hit.center_us - (anchor + step_us)) > kTightGridHitUs)
      confirmation = anchor + kStepUs;
    if (!end_ || std::llabs(hit.center_us - end_->time_us) > kDuplicateUs) {
      if (!end_ || hit.center_us > end_->time_us)
        end_ = EndCandidate{hit.center_us, confirmation,
                            check == ShortSpot::sequence ? hit.duration_us : 0, check};
      return;
    }
    end_->time_us = std::max(end_->time_us, hit.center_us);
    if (check == ShortSpot::sequence)
      end_->regular_duration_us = hit.duration_us;
    end_->short_spot = std::max(end_->short_spot, check);
    if (end_->confirmation_us &&
        (!confirmation || std::llabs(*confirmation - *end_->confirmation_us) > kTightGridHitUs))
      end_->confirmation_us.reset();
  }

  // An early fade can shift the centre of a long silence while its end still
  // lines up. Only use a closed silence from the existing 30 s probe. Do not
  // start another walk from this weaker match.
  std::optional<int64_t> trailing_fade() const {
    if (!end_->regular_duration_us || end_->time_us > INT64_MAX - 2 * kStepUs)
      return std::nullopt;
    const int64_t target = end_->time_us + 2 * kStepUs;
    const auto found = grid_probes_.find(target);
    if (found == grid_probes_.end() || found->second.kind != Kind::located)
      return std::nullopt;
    for (const auto &s : found->second.silences) {
      if (!s.reliable_audio || s.duration_us < 2'000'000 || s.duration_us > 3'000'000)
        continue;
      const auto early = __int128(target) - s.center_us;
      const auto offset = (s.duration_us - end_->regular_duration_us) / 2 - early;
      if (early > kGridHitUs && early <= 1'000'000 && offset >= -kTightGridHitUs &&
          offset <= kTightGridHitUs)
        return s.center_us;
    }
    return std::nullopt;
  }

  ProbeOutcome check_marker(int64_t time, ProbeCheck check, bool complete = false) {
    auto result = probe_({time, check, complete});
    if (result.kind == Kind::source_changed)
      stop_ = WalkReason::source_changed;
    else if (result.kind == Kind::cancelled)
      stop_ = WalkReason::cancelled;
    if (result.kind != Kind::located)
      confirmation_failed_ = true;
    return result;
  }

  std::optional<int64_t> confirm_observed_end() {
    if (stop_)
      return std::nullopt;
    // Extra confirmation must not consume the normal walk's decode/read budget.
    std::sort(confirmation_candidates_.begin(), confirmation_candidates_.end());
    size_t checked = 0;
    for (int64_t time : confirmation_candidates_) {
      if (end_ && time >= end_->time_us - kDuplicateUs)
        continue;
      if (checked >= kMaxEndMarkerCandidates &&
          (checked > kMaxEndMarkerCandidates || confirmation_failed_ || ended_seen_ || !end_ ||
           !end_->regular_duration_us)) {
        confirmation_failed_ = true;
        break;
      }
      ++checked;
      const auto result = check_marker(time, ProbeCheck::fresh_end_marker);
      if (result.confirmed_end_us)
        return result.confirmed_end_us;
      if (stop_ || result.kind == Kind::budget_exhausted || result.kind == Kind::failed)
        break;
    }
    return std::nullopt;
  }

  std::optional<int64_t> confirm_earlier_end() {
    if (stop_ || ended_seen_ || !end_ || !end_->confirmation_us ||
        __int128(*end_->confirmation_us) + kTightGridHitUs <= position_us_)
      return std::nullopt;
    return check_marker(*end_->confirmation_us, ProbeCheck::end_marker).confirmed_end_us;
  }

  std::vector<int64_t> confirmation_candidates_;
  std::span<const int64_t> anchors_, walked_;
  int64_t position_us_;
  const Probe &probe_;
  WalkOptions options_;
  std::map<int64_t, ProbeOutcome> grid_probes_;
  std::optional<EndCandidate> end_;
  std::optional<WalkReason> stop_;
  bool ended_seen_ = false;
  bool confirmation_failed_ = false;
};
} // namespace

WalkResult walk_grid(std::span<const int64_t> anchors_us, int64_t position_us, const Probe &probe,
                     const WalkOptions &options) {
  return Walker(position_us, probe, options).run(anchors_us);
}

WalkResult follow_short_spot(int64_t end_us, const Probe &probe, ShortSpot check) {
  WalkResult result;
  result.end_us = end_us;
  if (check == ShortSpot::none)
    return result;
  auto usable = [&](Kind kind) {
    if (kind == Kind::cancelled || kind == Kind::source_changed) {
      result.reason = kind == Kind::cancelled ? WalkReason::cancelled : WalkReason::source_changed;
      result.end_us.reset();
    }
    return kind == Kind::located;
  };
  // A single pause ten seconds into the programme is not enough. Require a
  // second boundary and keep every later hit aligned to the original end.
  constexpr int64_t first_us = 10'000'000;
  constexpr int max_following_spots = 4;
  int64_t previous = end_us;
  for (int n = 0; n <= max_following_spots; ++n) {
    const int64_t offset = first_us + n * kStepUs;
    if (end_us > INT64_MAX - offset)
      break;
    const int64_t target = end_us + offset;
    const auto outcome = probe({target, ProbeCheck::extension});
    if (!usable(outcome.kind))
      break;
    const auto match =
        std::find_if(outcome.silences.begin(), outcome.silences.end(), [&](const ProbeSilence &s) {
          return s.reliable_audio && s.duration_us >= kSceneSilenceLimitUs &&
                 std::llabs(s.center_us - target) <= kTightGridHitUs &&
                 (!n || std::llabs(s.center_us - previous - kStepUs) <= kTightGridHitUs);
        });
    if (match == outcome.silences.end())
      break;
    if (n) {
      // With only one regular step, accept a terminal 10 + 15 pair only.
      // Neither a truncated recording nor a continuing sequence qualifies.
      if (check == ShortSpot::pair) {
        for (int64_t step : {kStepUs, 2 * kStepUs}) {
          if (target > INT64_MAX - step)
            return result;
          const auto next = probe({target + step, ProbeCheck::extension, true});
          if (!usable(next.kind) ||
              std::any_of(next.silences.begin(), next.silences.end(), [&](const auto &s) {
                return std::llabs(s.center_us - (target + step)) <= kGridHitUs;
              }))
            return result;
        }
      }
      // The ordinary marker checks cover earlier candidates, not the landing
      // we would now cross. Keep it if the check fails or confirms an end.
      const auto marker = probe({*result.end_us, ProbeCheck::fresh_end_marker, true});
      if (!usable(marker.kind) || marker.confirmed_end_us)
        break;
      if (n == 1) {
        const auto after_ten = probe({previous, ProbeCheck::fresh_end_marker, true});
        if (!usable(after_ten.kind) || after_ten.confirmed_end_us)
          break;
      }
      result.end_us = match->center_us;
      if (check == ShortSpot::pair)
        break;
    }
    previous = match->center_us;
  }
  return result;
}
} // namespace kirino::commercial
