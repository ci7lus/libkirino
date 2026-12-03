// SPDX-License-Identifier: MPL-2.0
#include "si_fixture.hpp"
using namespace si_test;

static void pair_before_after_sections() {
  auto a = analysis();
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  input.add(0x11, sdt());
  input.add(0x27, eit_l());
  input.add(0x27, eit_l(1));
  feed(a.get(), input);
  auto first = snapshot(a.get());
  CHECK_EQ(view(first).event_count, 2u);
  CHECK_EQ(view(first).program_count, 2u);
  for (size_t i = 0; i < 2; ++i) {
    CHECK_EQ(view(first).events[i].source.value.ts.pid, 0x27);
    CHECK_EQ(view(first).programs[i].source.value.ts.pid, 0x27);
    CHECK_EQ(view(first).programs[i].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  }
  for (size_t i = 0; i < view(first).table_count; ++i)
    if (view(first).tables[i].pid == 0x27) {
      CHECK_EQ(view(first).tables[i].expected_sections, 4u);
      CHECK_EQ(view(first).tables[i].state, KIRINO_SI_PARTIAL);
    }
  Input tail;
  tail.cc = input.cc;
  tail.add(0x27, eit_l(2));
  tail.add(0x27, eit_l(3));
  feed(a.get(), tail, input.bytes.size());
  auto full = snapshot(a.get());
  CHECK_EQ(view(full).event_count, 2u);
  for (size_t i = 0; i < view(full).table_count; ++i)
    if (view(full).tables[i].pid == 0x27)
      CHECK_EQ(view(full).tables[i].state, KIRINO_SI_COMPLETE);
  CHECK_EQ(view(first).event_count, 2u);
}

static void pair_versions_and_after_corruption() {
  auto a = analysis();
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  input.add(0x27, eit_l());
  input.add(0x27, eit_l(1));
  feed(a.get(), input);
  Input next;
  next.cc = input.cc;
  auto bad = eit_l(2);
  bad.back() ^= 1;
  next.add(0x27, bad);
  feed(a.get(), next, input.bytes.size());
  auto valid = snapshot(a.get());
  CHECK_EQ(view(valid).programs[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  Input version;
  version.cc = next.cc;
  version.add(0x27, eit_l(1, 1));
  uint64_t offset = uint64_t(input.bytes.size()) + next.bytes.size();
  feed(a.get(), version, offset);
  auto partial = snapshot(a.get());
  CHECK_EQ(view(partial).events[0].version, 0u);
  CHECK_EQ(view(partial).programs[0].acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  Input complete;
  complete.cc = version.cc;
  complete.add(0x27, eit_l(0, 1));
  feed(a.get(), complete, offset + version.bytes.size());
  auto current = snapshot(a.get());
  CHECK_EQ(view(current).events[0].version, 1u);
  CHECK_EQ(view(current).programs[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
}

static void empty_pair_and_epoch() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  for (uint8_t n : {0, 1})
    input.add(0x27, section(0x4e, 100, 0, n, 1, {0, 42, 0, 7, 1, 0x4e}));
  feed(a.get(), input);
  auto first = snapshot(a.get());
  CHECK_EQ(view(first).event_count, 0u);
  CHECK_EQ(view(first).program_count, 2u);
  CHECK_EQ(view(first).programs[0].acquisition.state, KIRINO_ACQUISITION_ABSENT);
  KirinoObservationID identity{};
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 0, &identity), KIRINO_OK);
  Input next;
  next.add(0, pat());
  next.add(0x100, pmt());
  next.add(0x27, eit_l());
  next.add(0x27, eit_l(1));
  feed(a.get(), next);
  auto current = snapshot(a.get());
  CHECK_EQ(view(current).event_count, 2u);
  a.reset();
  CHECK_EQ(view(first).programs[0].acquisition.state, KIRINO_ACQUISITION_ABSENT);
}

static void pair_budget_is_enforced_before_publication() {
  KirinoAnalysisConfig config{};
  config.max_events = 1;
  auto a = analysis(&config);
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  input.add(0x27, eit_l());
  input.add(0x27, eit_l(1));
  CHECK_EQ(kirino_analysis_feed(a.get(), input.bytes.data(), input.bytes.size(), 0), KIRINO_LIMIT);
  auto result = snapshot(a.get());
  CHECK(view(result).event_count < 2u);
}

static void duplicate_repairs_corruption_and_preserves_owned_text() {
  auto a = analysis();
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  input.add(0x27, eit_l());
  input.add(0x27, eit_l(1));
  feed(a.get(), input);
  auto saved = snapshot(a.get());
  Input bad;
  bad.cc = input.cc;
  auto bytes = eit_l();
  bytes.back() ^= 1;
  bad.add(0x27, bytes);
  feed(a.get(), bad, input.bytes.size());
  auto broken = snapshot(a.get());
  CHECK(view(broken).programs[0].acquisition.state != KIRINO_ACQUISITION_AVAILABLE);
  Input repaired;
  repaired.cc = bad.cc;
  repaired.add(0x27, eit_l());
  feed(a.get(), repaired, uint64_t(input.bytes.size()) + bad.bytes.size());
  auto current = snapshot(a.get());
  CHECK_EQ(view(current).programs[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  a.reset();
  CHECK_EQ(view(saved).events[0].details.ts.short_events[0].name.raw[1], 'P');
}

static void h_l_share_the_event_budget() {
  for (bool low_first : {false, true}) {
    KirinoAnalysisConfig config{};
    config.max_events = 2;
    auto a = analysis(&config);
    Input first;
    first.add(0, pat());
    first.add(0x100, pmt());
    for (uint8_t n : {0, 1})
      first.add(low_first ? 0x27 : 0x12, low_first ? eit_l(n) : eit(n));
    feed(a.get(), first);
    CHECK_EQ(view(snapshot(a.get())).event_count, 2u);
    Input next;
    next.cc = first.cc;
    for (uint8_t n : {0, 1})
      next.add(low_first ? 0x12 : 0x27, low_first ? eit(n) : eit_l(n));
    CHECK_EQ(
        kirino_analysis_feed(a.get(), next.bytes.data(), next.bytes.size(), first.bytes.size()),
        KIRINO_LIMIT);
    CHECK_EQ(view(snapshot(a.get())).event_count, 2u);
  }
}

static void shared_sections_are_admitted_before_publication() {
  for (size_t limit : {3u, 4u}) {
    KirinoAnalysisConfig config{};
    config.max_sections = limit;
    auto a = analysis(&config);
    Input first;
    first.add(0, pat());
    first.add(0x100, pmt());
    first.add(0x27, eit_l());
    feed(a.get(), first);
    CHECK_EQ(view(snapshot(a.get())).section_count, 3u);
    Input next;
    next.cc = first.cc;
    next.add(0x27, eit_l(1));
    const auto status =
        kirino_analysis_feed(a.get(), next.bytes.data(), next.bytes.size(), first.bytes.size());
    CHECK_EQ(status, limit == 3 ? KIRINO_LIMIT : KIRINO_OK);
    CHECK_LE(view(snapshot(a.get())).section_count, limit);
    CHECK_EQ(view(snapshot(a.get())).event_count, limit == 3 ? 0u : 2u);
  }
}

static void after_error_does_not_hide_pair_error() {
  auto a = analysis();
  Input first;
  first.add(0, pat());
  first.add(0x100, pmt());
  first.add(0x27, eit_l());
  first.add(0x27, eit_l(1));
  feed(a.get(), first);
  Input after;
  after.cc = first.cc;
  auto bad_after = eit_l(2);
  bad_after.back() ^= 1;
  after.add(0x27, bad_after);
  feed(a.get(), after, first.bytes.size());
  auto saved = snapshot(a.get());
  CHECK_EQ(view(saved).programs[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  const auto revision = view(saved).acquisition.state_revision;
  Input pair;
  pair.cc = after.cc;
  auto bad_pair = eit_l();
  bad_pair.back() ^= 1;
  pair.add(0x27, bad_pair);
  feed(a.get(), pair, uint64_t(first.bytes.size()) + after.bytes.size());
  auto broken = snapshot(a.get());
  CHECK(view(broken).programs[0].acquisition.reasons & KIRINO_ACQUISITION_REASON_INVALID);
  CHECK(view(broken).acquisition.state_revision > revision);
  CHECK_EQ(view(saved).programs[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
}

static void evicted_pair_drops_cached_events() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.max_sections = 2;
  auto a = analysis(&config);
  Input first;
  first.add(0x27, eit_l());
  first.add(0x27, eit_l(1));
  first.pad();
  feed(a.get(), first);
  auto saved = snapshot(a.get());
  CHECK_EQ(view(saved).event_count, 2u);
  Input next;
  next.cc = first.cc;
  next.add(0x14, tdt());
  feed(a.get(), next, first.bytes.size());
  auto current = snapshot(a.get());
  CHECK_EQ(view(current).program_count, 0u);
  CHECK_EQ(view(current).event_count, 0u);
  CHECK_EQ(view(saved).event_count, 2u);
}

void oneseg_si_tests() {
  pair_before_after_sections();
  pair_versions_and_after_corruption();
  empty_pair_and_epoch();
  pair_budget_is_enforced_before_publication();
  duplicate_repairs_corruption_and_preserves_owned_text();
  h_l_share_the_event_budget();
  shared_sections_are_admitted_before_publication();
  after_error_does_not_hide_pair_error();
  evicted_pair_drops_cached_events();
}
