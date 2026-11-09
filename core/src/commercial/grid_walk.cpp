// SPDX-License-Identifier: MPL-2.0
#include "commercial/grid_walk.hpp"
#include <cstdlib>
#include <map>

namespace kirino::commercial {
namespace {
using Kind = ProbeOutcome::Kind;
constexpr int64_t kStepUs = 15'000'000;

class Walker {
public:
  Walker(int64_t position_us, const Probe &probe, const WalkOptions &options)
      : position_us_(position_us), probe_(probe), options_(options) {}

  WalkResult run(std::span<const int64_t> anchors_us) {
    size_t walked = 0;
    for (int64_t anchor : anchors_us) {
      ended_seen_ = false;
      walk_from(anchor);
      if (stop_)
        break;
      // A press outside a break finds no end, so older anchors would only add requests.
      if (options_.effort == SearchEffort::economical && (end_us_ || ++walked == 2))
        break;
    }
    WalkResult result;
    result.reason = stop_         ? *stop_
                    : ended_seen_ ? WalkReason::source_ended
                                  : WalkReason::grid_ended;
    if (!stop_ || (*stop_ != WalkReason::source_changed && *stop_ != WalkReason::cancelled))
      result.end_us = end_us_;
    return result;
  }

private:
  enum class Step { hit, miss, unlocated, stopped };

  // Probes one target. A hit is the silence nearest the target within 600 ms.
  Step probe(int64_t target, int64_t &hit) {
    auto found = done_.find(target);
    if (found == done_.end())
      found = done_.emplace(target, probe_(target)).first;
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
    std::optional<int64_t> best;
    for (int64_t s : o.silences_us)
      if (std::llabs(s - target) <= kGridHitUs &&
          (!best || std::llabs(s - target) < std::llabs(*best - target)))
        best = s;
    if (!best)
      return Step::miss;
    hit = *best;
    return Step::hit;
  }

  void walk_from(int64_t anchor) {
    for (;;) {
      bool unlocated = false;
      int64_t hit = 0;
      bool moved = false;
      for (int64_t offset : {2 * kStepUs, kStepUs}) {
        Step s = probe(anchor + offset, hit);
        if (s == Step::stopped)
          return;
        if (s == Step::hit) {
          moved = true;
          break;
        }
        unlocated |= s == Step::unlocated;
      }
      if (!moved && (unlocated || options_.effort == SearchEffort::thorough)) {
        for (int64_t offset : {4 * kStepUs, 3 * kStepUs}) {
          Step s = probe(anchor + offset, hit);
          if (s == Step::stopped)
            return;
          if (s == Step::hit) {
            moved = true;
            break;
          }
        }
      }
      if (!moved || hit <= anchor)
        return;
      anchor = hit;
      if (hit > position_us_ && (!end_us_ || hit > *end_us_))
        end_us_ = hit;
    }
  }

  int64_t position_us_;
  const Probe &probe_;
  WalkOptions options_;
  std::map<int64_t, ProbeOutcome> done_;
  std::optional<int64_t> end_us_;
  std::optional<WalkReason> stop_;
  bool ended_seen_ = false;
};
} // namespace

WalkResult walk_grid(std::span<const int64_t> anchors_us, int64_t position_us, const Probe &probe,
                     const WalkOptions &options) {
  return Walker(position_us, probe, options).run(anchors_us);
}
} // namespace kirino::commercial
