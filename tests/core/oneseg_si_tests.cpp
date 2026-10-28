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
    CHECK_EQ(view(first).events[i].eit_pid, 0x27);
    CHECK_EQ(view(first).programs[i].eit_pid, 0x27);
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
  uint64_t offset = input.bytes.size() + next.bytes.size();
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
  feed(a.get(), repaired, input.bytes.size() + bad.bytes.size());
  auto current = snapshot(a.get());
  CHECK_EQ(view(current).programs[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  a.reset();
  CHECK_EQ(view(saved).events[0].short_events[0].name.raw[1], 'P');
}

void oneseg_si_tests() {
  pair_before_after_sections();
  pair_versions_and_after_corruption();
  empty_pair_and_epoch();
  pair_budget_is_enforced_before_publication();
  duplicate_repairs_corruption_and_preserves_owned_text();
}
