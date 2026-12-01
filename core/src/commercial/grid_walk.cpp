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
    for (int64_t anchor : anchors_us) {
      ended_seen_ = false;
      walk_from(anchor);
      if (stop_)
        break;
      if (options_.effort == SearchEffort::economical && end_)
        break;
    }
    auto earlier_end = confirm_earlier_end();
    if (!earlier_end)
      earlier_end = confirm_observed_end();
    WalkResult result;
    result.reason = stop_         ? *stop_
                    : ended_seen_ ? WalkReason::source_ended
                                  : WalkReason::grid_ended;
    if (end_ &&
        (!stop_ || (*stop_ != WalkReason::source_changed && *stop_ != WalkReason::cancelled)))
      result.end_us = earlier_end.value_or(end_->time_us);
    return result;
  }

private:
  enum class Step { hit, miss, unlocated, stopped };

  struct EndCandidate {
    int64_t time_us;
    std::optional<int64_t> confirmation_us;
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
    for (;;) {
      bool unlocated = false;
      ProbeSilence hit{};
      int64_t step_us = 0;
      for (int64_t offset : {2 * kStepUs, kStepUs}) {
        Step s = probe({anchor + offset}, hit);
        if (s == Step::stopped)
          return;
        if (s == Step::hit) {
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
      }
      if (!step_us || hit.center_us <= anchor)
        return;
      if (hit.center_us > position_us_) {
        remember_end(anchor, step_us, hit, found_forward_silence);
        found_forward_silence = true;
      }
      anchor = hit.center_us;
    }
  }

  void remember_end(int64_t anchor, int64_t step_us, ProbeSilence hit, bool found_forward_silence) {
    if (confirmation_candidates_.size() < kMaxEndMarkerCandidates &&
        std::none_of(
            confirmation_candidates_.begin(), confirmation_candidates_.end(),
            [&](int64_t time) { return std::llabs(time - hit.center_us) <= kDuplicateUs; }))
      confirmation_candidates_.push_back(hit.center_us);
    std::optional<int64_t> confirmation;
    if (step_us == kStepUs && found_forward_silence && hit.duration_us < kShortSilenceUs)
      confirmation = anchor;
    else if (step_us == 2 * kStepUs &&
             std::llabs(hit.center_us - (anchor + step_us)) > kTightGridHitUs)
      confirmation = anchor + kStepUs;
    if (!end_ || std::llabs(hit.center_us - end_->time_us) > kDuplicateUs) {
      if (!end_ || hit.center_us > end_->time_us)
        end_ = EndCandidate{hit.center_us, confirmation};
      return;
    }
    end_->time_us = std::max(end_->time_us, hit.center_us);
    if (end_->confirmation_us &&
        (!confirmation || std::llabs(*confirmation - *end_->confirmation_us) > kTightGridHitUs))
      end_->confirmation_us.reset();
  }

  std::optional<int64_t> confirm_observed_end() {
    if (stop_ || !end_)
      return std::nullopt;
    // Extra confirmation must not consume the normal walk's decode/read budget.
    std::sort(confirmation_candidates_.begin(), confirmation_candidates_.end());
    for (int64_t time : confirmation_candidates_) {
      if (time >= end_->time_us - kDuplicateUs)
        continue;
      const auto result = probe_({time, ProbeCheck::fresh_end_marker});
      if (result.kind == Kind::source_changed) {
        stop_ = WalkReason::source_changed;
        break;
      }
      if (result.kind == Kind::cancelled) {
        stop_ = WalkReason::cancelled;
        break;
      }
      if (result.confirmed_end_us)
        return result.confirmed_end_us;
      if (result.kind == Kind::budget_exhausted || result.kind == Kind::failed)
        break;
    }
    return std::nullopt;
  }

  std::optional<int64_t> confirm_earlier_end() {
    if (stop_ || ended_seen_ || !end_ || !end_->confirmation_us ||
        __int128(*end_->confirmation_us) + kTightGridHitUs <= position_us_)
      return std::nullopt;
    const auto result = probe_({*end_->confirmation_us, ProbeCheck::end_marker});
    if (result.kind == Kind::source_changed)
      stop_ = WalkReason::source_changed;
    else if (result.kind == Kind::cancelled)
      stop_ = WalkReason::cancelled;
    else
      return result.confirmed_end_us;
    return std::nullopt;
  }

  std::vector<int64_t> confirmation_candidates_;
  int64_t position_us_;
  const Probe &probe_;
  WalkOptions options_;
  std::map<int64_t, ProbeOutcome> grid_probes_;
  std::optional<EndCandidate> end_;
  std::optional<WalkReason> stop_;
  bool ended_seen_ = false;
};
} // namespace

WalkResult walk_grid(std::span<const int64_t> anchors_us, int64_t position_us, const Probe &probe,
                     const WalkOptions &options) {
  return Walker(position_us, probe, options).run(anchors_us);
}
} // namespace kirino::commercial
