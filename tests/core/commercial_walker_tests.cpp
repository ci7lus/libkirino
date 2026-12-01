// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "commercial/grid_walk.hpp"
#include <iostream>
#include <utility>
#include <vector>

namespace {
using namespace kirino::commercial;
using Kind = ProbeOutcome::Kind;
constexpr int64_t S = 1'000'000;

// Answers from a list of silences. Targets in `unlocated` are unlocated and
// targets at or past `source_end` are ended.
struct Script {
  std::vector<int64_t> silences;
  std::vector<int64_t> unlocated;
  int64_t source_end = INT64_MAX;
  std::vector<int64_t> probed;

  ProbeOutcome operator()(int64_t target) {
    probed.push_back(target);
    for (int64_t u : unlocated)
      if (u == target)
        return {Kind::unlocated, {}};
    if (target >= source_end)
      return {Kind::ended, {}};
    std::vector<ProbeSilence> found;
    for (int64_t center : silences)
      found.push_back({center, S});
    return {Kind::located, std::move(found)};
  }
};

std::vector<int64_t> secs(std::initializer_list<double> v) {
  std::vector<int64_t> out;
  for (double s : v)
    out.push_back(int64_t(s * S));
  return out;
}

WalkResult walk(Script &script, std::vector<int64_t> anchors, int64_t position,
                SearchEffort effort = SearchEffort::economical) {
  return walk_grid(anchors, position,
                   [&](ProbePoint point) {
                     if (point.check == ProbeCheck::fresh_end_marker)
                       return ProbeOutcome{};
                     if (point.check == ProbeCheck::end_marker)
                       return ProbeOutcome{};
                     return script(point.time_us);
                   },
                   {effort});
}

void expect_probed(const Script &s, std::initializer_list<double> v) { CHECK(s.probed == secs(v)); }

void walks_30s_steps_to_the_last_silence() {
  Script s{secs({0, 30, 60, 90})};
  auto r = walk(s, {0}, 0);
  expect_probed(s, {30, 60, 90, 120, 105});
  CHECK_EQ(*r.end_us, 90 * S);
  CHECK(r.reason == WalkReason::grid_ended);
  CHECK_EQ(r.reads, 0u);
  CHECK_EQ(r.bytes, 0u);
}

void a_miss_steps_back_15s() {
  Script s{secs({0, 15, 45})};
  auto r = walk(s, {0}, 0);
  expect_probed(s, {30, 15, 45, 75, 60});
  CHECK_EQ(*r.end_us, 45 * S);
}

void stops_when_both_points_miss() {
  Script s{secs({0, 30})};
  auto r = walk(s, {0}, 0);
  expect_probed(s, {30, 60, 45});
  CHECK_EQ(*r.end_us, 30 * S);
}

void unlocated_extends_to_60_and_45s() {
  Script s{secs({0, 60}), secs({30})};
  auto r = walk(s, {0}, 0);
  CHECK(s.probed.size() >= 3);
  CHECK(std::vector<int64_t>(s.probed.begin(), s.probed.begin() + 3) == secs({30, 15, 60}));
  CHECK_EQ(*r.end_us, 60 * S);
}

void economical_located_misses_do_not_extend() {
  Script s{secs({0, 60})};
  auto r = walk(s, {0}, 0);
  expect_probed(s, {30, 15});
  CHECK(!r.end_us);
}

void thorough_always_extends() {
  Script s{secs({0, 60})};
  auto r = walk(s, {0}, 0, SearchEffort::thorough);
  CHECK(std::vector<int64_t>(s.probed.begin(), s.probed.begin() + 3) == secs({30, 15, 60}));
  CHECK_EQ(*r.end_us, 60 * S);
}

void economical_tries_older_anchors_only_without_an_end() {
  Script a{secs({0, 30, 100})};
  walk(a, {0, 100 * S}, 0); // Newest anchor 0 finds 30: older never probed.
  CHECK(a.probed.front() == 30 * S);
  for (int64_t target : a.probed)
    CHECK(target < 100 * S);
  Script b{secs({-40, -10})};
  auto r = walk(b, {0, -40 * S}, -45 * S); // Newest 0 finds nothing, older -40 is walked.
  CHECK_EQ(*r.end_us, -10 * S);
}

void thorough_tries_every_anchor() {
  Script s{secs({0, 30, 200, 230})};
  auto r = walk(s, {0, 200 * S}, 0, SearchEffort::thorough);
  CHECK_EQ(*r.end_us, 230 * S);
}

void hit_is_within_600ms() {
  Script a{secs({0, 30.5})};
  CHECK_EQ(*walk(a, {0}, 0).end_us, int64_t(30.5 * S));
  Script b{secs({0, 30.7})};
  CHECK(!walk(b, {0}, 0).end_us);
  Script c{secs({0, 30.6})};
  CHECK(walk(c, {0}, 0).end_us.has_value());
}

void hit_moves_the_anchor_to_the_real_silence() {
  Script s{secs({0, 30.4, 60.4})};
  CHECK_EQ(*walk(s, {0}, 0).end_us, int64_t(60.4 * S));
}

void keeps_the_furthest_end_of_all_anchors() {
  // The newest anchor is off grid and reaches only 20; the older one is on grid.
  Script s{secs({0, 20, 30, 60})};
  auto r = walk(s, {20 * S, 0}, 0, SearchEffort::thorough);
  CHECK_EQ(*r.end_us, 60 * S);
}

void an_anchor_that_stays_behind_position_is_no_end() {
  Script s{secs({0, 30})};
  CHECK(!walk(s, {0}, 100 * S).end_us);
}

void budget_exhausted_returns_the_furthest_so_far() {
  int calls = 0;
  auto r = walk_grid(std::vector<int64_t>{0}, 0,
                     [&](ProbePoint) -> ProbeOutcome {
                       if (++calls == 3)
                         return {Kind::budget_exhausted, {}};
                       return {Kind::located, {{0, S}, {30 * S, S}, {60 * S, S}}};
                     },
                     {});
  CHECK(r.reason == WalkReason::budget_exhausted);
  CHECK_EQ(*r.end_us, 60 * S);
}

void failed_probe_returns_read_failed_with_the_furthest_so_far() {
  int calls = 0;
  auto r = walk_grid(std::vector<int64_t>{0}, 0,
                     [&](ProbePoint) -> ProbeOutcome {
                       if (++calls == 2)
                         return {Kind::failed, {}};
                       return {Kind::located, {{0, S}, {30 * S, S}}};
                     },
                     {});
  CHECK(r.reason == WalkReason::read_failed);
  CHECK_EQ(*r.end_us, 30 * S);
}

void ended_point_is_a_miss() {
  Script s{secs({0, 15}), {}, 30 * S};
  auto r = walk(s, {0}, 0);
  expect_probed(s, {30, 15, 45}); // 30 is finished and not probed again.
  CHECK_EQ(*r.end_us, 15 * S);
}

void source_ended_needs_no_later_point() {
  Script s{secs({0}), {}, 0};
  auto r = walk(s, {0}, 0);
  CHECK(r.reason == WalkReason::source_ended);
  CHECK(!r.end_us);
  Script t{secs({0, 30})};
  CHECK(walk(t, {0}, 0).reason == WalkReason::grid_ended);
}

void unlocated_counts_as_a_miss() {
  Script s{secs({0}), secs({30, 15})};
  auto r = walk(s, {0}, 0);
  CHECK(!r.end_us);
  CHECK(r.reason == WalkReason::grid_ended);
  expect_probed(s, {30, 15, 60, 45});
}

void source_changed_and_cancelled_stop_with_no_end() {
  for (Kind k : {Kind::source_changed, Kind::cancelled}) {
    int calls = 0;
    auto r = walk_grid(std::vector<int64_t>{0, -10 * S}, 0,
                       [&](ProbePoint) -> ProbeOutcome {
                         if (++calls == 2)
                           return {k, {}};
                         return {Kind::located, {{0, S}, {30 * S, S}}};
                       },
                       {});
    CHECK(!r.end_us);
    CHECK(r.reason == (k == Kind::cancelled ? WalkReason::cancelled : WalkReason::source_changed));
    CHECK_EQ(calls, 2);
  }
}

void unlocated_extends_then_continues_from_a_hit() {
  Script s{secs({0, 60, 90}), secs({30})};
  auto r = walk(s, {0}, 0);
  CHECK(std::vector<int64_t>(s.probed.begin(), s.probed.begin() + 4) == secs({30, 15, 60, 90}));
  CHECK_EQ(*r.end_us, 90 * S);
}

void a_finished_target_is_not_probed_twice() {
  Script s{secs({0, 30})};
  walk(s, {0, 0}, 0, SearchEffort::thorough);
  for (size_t i = 0; i < s.probed.size(); ++i)
    for (size_t j = i + 1; j < s.probed.size(); ++j)
      CHECK(s.probed[i] != s.probed[j]);
}

void another_path_through_the_midpoint_keeps_the_later_end() {
  Script script{secs({15, 30.5})};
  const auto result = walk_grid(std::vector<int64_t>{0, -15 * S}, S,
                                [&](ProbePoint point) -> ProbeOutcome {
                                  if (point.check == ProbeCheck::fresh_end_marker)
                                    return ProbeOutcome{};
                                  if (point.check == ProbeCheck::end_marker)
                                    return {Kind::located, {}, 15 * S};
                                  return script(point.time_us);
                                },
                                {SearchEffort::thorough});
  CHECK_EQ(*result.end_us, int64_t(30.5 * S));
}

void two_measurements_of_one_silence_share_the_same_end_evidence() {
  const auto result = walk_grid(std::vector<int64_t>{0, -15 * S}, S,
                                [](ProbePoint point) -> ProbeOutcome {
                                  if (point.check == ProbeCheck::fresh_end_marker)
                                    return ProbeOutcome{};
                                  if (point.check == ProbeCheck::end_marker)
                                    return {Kind::located, {}, 15 * S};
                                  if (point.time_us == 30 * S)
                                    return {Kind::located, {{30 * S + 505'000, S}}};
                                  if (point.time_us == 15 * S)
                                    return {Kind::located, {{15 * S + 3'000, S}}};
                                  if (point.time_us == 30 * S + 3'000)
                                    return {Kind::located, {{30 * S + 503'000, S}}};
                                  return {};
                                },
                                {SearchEffort::thorough});
  CHECK_EQ(*result.end_us, 30 * S + 505'000);
}

void scene_checks_reject_continuous_pauses_below_700ms() {
  for (const auto [duration, continuous_end] :
       std::vector<std::pair<int64_t, int64_t>>{{399'999, 30 * S},
                                                {400'000, 30 * S},
                                                {615'000, 30 * S},
                                                {699'999, 30 * S},
                                                {700'000, 90 * S},
                                                {700'001, 90 * S}}) {
    for (bool continuous : {false, true}) {
      const auto result = walk_grid(std::vector<int64_t>{0}, 5 * S,
                                    [&](ProbePoint point) -> ProbeOutcome {
                                      if (point.time_us == 30 * S)
                                        return {Kind::located, {{30 * S, S}}};
                                      if (point.time_us == 90 * S)
                                        return {Kind::located, {{90 * S, duration, continuous}}};
                                      return {Kind::located, {}};
                                    },
                                    {SearchEffort::thorough});
      CHECK(result.end_us);
      CHECK_EQ(*result.end_us, continuous ? continuous_end : 90 * S);
    }
  }
}

void silence_only_checks_keep_continuous_pauses() {
  for (int64_t duration : {399'999, 400'000, 615'000, 699'999, 700'000, 700'001}) {
    const auto result = walk_grid(std::vector<int64_t>{0}, 5 * S,
                                  [&](ProbePoint point) -> ProbeOutcome {
                                    if (point.time_us == 30 * S)
                                      return {Kind::located, {{30 * S, duration, true}}};
                                    return {Kind::located, {}};
                                  },
                                  {SearchEffort::thorough});
    CHECK(result.end_us);
    CHECK_EQ(*result.end_us, 30 * S);
  }
}

void end_confirmation_keeps_the_400ms_boundary() {
  for (const auto [duration, expected_end] :
       std::vector<std::pair<int64_t, int64_t>>{{399'999, 30 * S},
                                                {400'000, 45 * S},
                                                {400'001, 45 * S},
                                                {615'000, 45 * S},
                                                {699'999, 45 * S},
                                                {700'000, 45 * S}}) {
    const auto result = walk_grid(std::vector<int64_t>{0}, 5 * S,
                                  [&](ProbePoint point) -> ProbeOutcome {
                                    if (point.check == ProbeCheck::fresh_end_marker)
                                      return ProbeOutcome{};
                                    if (point.check == ProbeCheck::end_marker)
                                      return {Kind::located, {}, 30 * S};
                                    if (point.time_us == 30 * S)
                                      return {Kind::located, {{30 * S, S}}};
                                    if (point.time_us == 45 * S)
                                      return {Kind::located, {{45 * S, duration, true}}};
                                    return {Kind::located, {}};
                                  },
                                  {SearchEffort::thorough});
    CHECK(result.end_us);
    CHECK_EQ(*result.end_us, expected_end);
  }
}

void fresh_end_evidence_stops_at_an_observed_boundary() {
  std::vector<int64_t> checked;
  bool walk_finished = false;
  const auto result =
      walk_grid(std::vector<int64_t>{0}, S,
                [&](ProbePoint point) -> ProbeOutcome {
                  if (point.check == ProbeCheck::fresh_end_marker) {
                    CHECK(walk_finished);
                    checked.push_back(point.time_us);
                    return {Kind::located,
                            {},
                            point.time_us == 60 * S ? std::optional(60 * S) : std::nullopt};
                  }
                  if (point.check == ProbeCheck::end_marker)
                    return {};
                  walk_finished |= point.time_us == 105 * S;
                  return {Kind::located, {{30 * S, S}, {60 * S, S}, {90 * S, S}}};
                },
                {});
  CHECK_EQ(*result.end_us, 60 * S);
  CHECK(checked == secs({30, 60}));
}

void missing_fresh_evidence_preserves_the_grid_end() {
  for (Kind status : {Kind::unlocated, Kind::failed, Kind::budget_exhausted, Kind::cancelled,
                      Kind::source_changed}) {
    int confirmations = 0;
    const auto result = walk_grid(std::vector<int64_t>{0}, S,
                                  [&](ProbePoint point) -> ProbeOutcome {
                                    if (point.check == ProbeCheck::fresh_end_marker) {
                                      ++confirmations;
                                      return {status, {}};
                                    }
                                    if (point.check == ProbeCheck::end_marker)
                                      return {};
                                    return {Kind::located, {{30 * S, S}, {60 * S, S}, {90 * S, S}}};
                                  },
                                  {});
    if (status == Kind::cancelled || status == Kind::source_changed) {
      CHECK(!result.end_us);
      CHECK(result.reason ==
            (status == Kind::cancelled ? WalkReason::cancelled : WalkReason::source_changed));
    } else {
      CHECK_EQ(*result.end_us, 90 * S);
      CHECK(result.reason == WalkReason::grid_ended);
    }
    CHECK_EQ(confirmations, status == Kind::unlocated ? 2 : 1);
  }
}

void fresh_confirmation_is_bounded_and_deduplicates_candidates() {
  for (int count : {3, 6}) {
    std::vector<int64_t> checked;
    const auto result = walk_grid(std::vector<int64_t>{0, 1'000}, S,
                                  [&](ProbePoint point) -> ProbeOutcome {
                                    if (point.check == ProbeCheck::fresh_end_marker) {
                                      checked.push_back(point.time_us);
                                      return {};
                                    }
                                    if (point.check == ProbeCheck::end_marker)
                                      return {};
                                    // The second anchor observes the same silences 1 ms later.
                                    const auto shift = point.time_us % S;
                                    std::vector<ProbeSilence> silences;
                                    for (int n = 1; n <= count; ++n)
                                      silences.push_back({n * 30 * S + shift, S});
                                    return {Kind::located, std::move(silences)};
                                  },
                                  {SearchEffort::thorough});
    CHECK_EQ(*result.end_us, count * 30 * S + 1'000);
    CHECK(checked == (count == 3 ? secs({30, 60}) : secs({30, 60, 90, 120})));
  }
}

void legacy_end_confirmation_precedes_fresh_candidate_checks() {
  int fresh_checks = 0;
  const auto result = walk_grid(std::vector<int64_t>{0}, S,
                                [&](ProbePoint point) -> ProbeOutcome {
                                  if (point.check == ProbeCheck::fresh_end_marker) {
                                    ++fresh_checks;
                                    return {Kind::located, {}, 30 * S};
                                  }
                                  if (point.check == ProbeCheck::end_marker)
                                    return {Kind::located, {}, 45 * S};
                                  return {Kind::located, {{30 * S, S}, {60 * S + 500'000, S}}};
                                },
                                {});
  CHECK_EQ(*result.end_us, 45 * S);
  CHECK_EQ(fresh_checks, 0);
}
} // namespace

int main() {
  try {
    walks_30s_steps_to_the_last_silence();
    a_miss_steps_back_15s();
    stops_when_both_points_miss();
    unlocated_extends_to_60_and_45s();
    economical_located_misses_do_not_extend();
    thorough_always_extends();
    economical_tries_older_anchors_only_without_an_end();
    thorough_tries_every_anchor();
    hit_is_within_600ms();
    hit_moves_the_anchor_to_the_real_silence();
    keeps_the_furthest_end_of_all_anchors();
    an_anchor_that_stays_behind_position_is_no_end();
    budget_exhausted_returns_the_furthest_so_far();
    failed_probe_returns_read_failed_with_the_furthest_so_far();
    ended_point_is_a_miss();
    source_ended_needs_no_later_point();
    unlocated_counts_as_a_miss();
    source_changed_and_cancelled_stop_with_no_end();
    unlocated_extends_then_continues_from_a_hit();
    a_finished_target_is_not_probed_twice();
    another_path_through_the_midpoint_keeps_the_later_end();
    two_measurements_of_one_silence_share_the_same_end_evidence();
    scene_checks_reject_continuous_pauses_below_700ms();
    silence_only_checks_keep_continuous_pauses();
    end_confirmation_keeps_the_400ms_boundary();
    fresh_end_evidence_stops_at_an_observed_boundary();
    missing_fresh_evidence_preserves_the_grid_end();
    fresh_confirmation_is_bounded_and_deduplicates_candidates();
    legacy_end_confirmation_precedes_fresh_candidate_checks();
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
