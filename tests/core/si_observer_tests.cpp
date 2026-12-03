// SPDX-License-Identifier: MPL-2.0
#include "si/si_internal.hpp"
#include "si/ts_observer.hpp"
#include "si_fixture.hpp"
#include <iostream>
using namespace si_test;

static KirinoAcquisitionSummary query(KirinoAnalysis *a) {
  KirinoAcquisitionSummary q{};
  CHECK_EQ(kirino_analysis_query(a, &q), KIRINO_OK);
  return q;
}

static void physical_intervals_and_partial_sections() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  kirino::TSObserver observer(a.get());
  Input i;
  i.add(0, pat());
  i.add(0x100, pmt());
  i.add(0x11, sdt());
  CHECK_EQ(observer.observe(i.bytes, 500), KIRINO_OK);
  auto first = query(a.get());
  CHECK_EQ(first.services.state, KIRINO_ACQUISITION_AVAILABLE);
  auto old = snapshot(a.get());
  auto long_sdt = sdt(1, Bytes(180, 0xa2));
  auto fragment = packet(0x11, 1, true, std::span(long_sdt).first(183));
  CHECK_EQ(observer.observe(fragment, 500 + i.bytes.size()), KIRINO_OK);
  CHECK_EQ(query(a.get()).services.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(observer.seek(9000), KIRINO_OK);
  auto second = query(a.get());
  CHECK_EQ(second.observation.source.value, first.observation.source.value);
  CHECK_GT(second.observation.acquisition_epoch, first.observation.acquisition_epoch);
  CHECK_EQ(second.services.state, KIRINO_ACQUISITION_UNOBSERVED);
  auto tail = packet(0x11, 2, false, std::span(long_sdt).subspan(183));
  CHECK_EQ(observer.observe(tail, 9000), KIRINO_OK);
  CHECK_EQ(query(a.get()).services.state, KIRINO_ACQUISITION_UNOBSERVED);
  // A reread at the same physical offset starts another acquisition.
  CHECK_EQ(observer.observe(i.bytes, 9000), KIRINO_OK);
  auto third = query(a.get());
  CHECK_GT(third.observation.acquisition_epoch, second.observation.acquisition_epoch);
  CHECK_EQ(third.services.state, KIRINO_ACQUISITION_AVAILABLE);
  // A successful seek is an explicit boundary even at the expected offset.
  CHECK_EQ(observer.seek(9000 + i.bytes.size()), KIRINO_OK);
  CHECK_GT(query(a.get()).observation.acquisition_epoch, third.observation.acquisition_epoch);
  a.reset();
  CHECK_EQ(view(old).services[0].name.raw[1], 'A');
}

static void continuous_input_exceeds_finite_budget() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto live = analysis(&config), finite = analysis();
  Input block;
  for (size_t n = 0; n < 128; ++n)
    block.add(0x1fff, {});
  const uint64_t bound = 64 * 1024 * 1024 + uint64_t(block.bytes.size());
  KirinoStatus finite_status = KIRINO_OK;
  for (uint64_t offset = 0; offset < bound; offset += block.bytes.size()) {
    CHECK_EQ(kirino_analysis_feed(live.get(), block.bytes.data(), block.bytes.size(), offset),
             KIRINO_OK);
    if (finite_status == KIRINO_OK)
      finite_status =
          kirino_analysis_feed(finite.get(), block.bytes.data(), block.bytes.size(), offset);
  }
  CHECK_EQ(finite_status, KIRINO_LIMIT);
  CHECK(!query(live.get()).finished);
  CHECK_EQ(kirino_analysis_begin_epoch(finite.get(), 0, nullptr), KIRINO_UNSUPPORTED);
}

static void bounded_observer_and_retained_generations() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.max_sections = 2;
  config.max_parsed_bytes = 4096;
  auto a = analysis(&config);
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, pmt());
  initial.pad();
  feed(a.get(), initial);
  auto retained = snapshot(a.get());
  uint64_t offset = initial.bytes.size();
  for (unsigned n = 1; n <= 100; ++n) {
    Input next;
    next.cc[0] = n;
    next.add(0, pat(n & 31));
    CHECK_EQ(kirino_analysis_feed(a.get(), next.bytes.data(), next.bytes.size(), offset),
             KIRINO_OK);
    offset += next.bytes.size();
  }
  CHECK(!query(a.get()).finished);
  CHECK_EQ(view(retained).service_count, 1);
  KirinoAnalysisProgress p{};
  CHECK_EQ(kirino_analysis_progress(a.get(), &p), KIRINO_OK);
  CHECK_LE(p.retained_parsed_bytes, config.max_parsed_bytes);
  CHECK(query(a.get()).components.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK_EQ(query(a.get()).components.state, KIRINO_ACQUISITION_STALE);
}

static void unknown_codec_does_not_block_si() {
  auto a = analysis();
  Input i;
  i.add(0, pat());
  i.add(0x100, section(2, 100, 0, 0, 0, {0xe1, 1, 0xf0, 0, 0x99, 0xe1, 1, 0xf0, 0}));
  i.add(0x11, sdt());
  feed(a.get(), i);
  auto s = snapshot(a.get());
  CHECK_EQ(query(a.get()).components.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(view(s).services[0].components[0].transport.value.ts.stream_type, 0x99);
}

static void paired_programs_share_one_epoch_and_release_authority() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, pmt());
  initial.add(0x11, sdt());
  initial.pad();
  KirinoTrackID original{};
  std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)> held(
      nullptr, kirino_si_snapshot_release);
  {
    kirino::TSObserver observer(a.get(), true);
    bool rejected = false;
    try {
      kirino::TSObserver duplicate(a.get(), true);
    } catch (const kirino::api::Error &e) {
      rejected = e.status == KIRINO_INVALID_DATA;
    }
    CHECK(rejected);
    CHECK_EQ(observer.observe(initial.bytes, 500), KIRINO_OK);
    CHECK_EQ(query(a.get()).observation.acquisition_epoch,
             observer.programs()->summary.observation.acquisition_epoch);
    held = snapshot(a.get());
    original = view(held).services[0].components[0].id;
    auto before = query(a.get()).observation.acquisition_epoch;
    CHECK_EQ(observer.seek(9000), KIRINO_OK);
    CHECK_EQ(query(a.get()).observation.acquisition_epoch, before + 1);
    CHECK_EQ(observer.programs()->summary.observation.acquisition_epoch, before + 1);
    CHECK_EQ(observer.observe(initial.bytes, 9000), KIRINO_OK);
  }
  CHECK(!a->ts()->program_authority);
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 15000, nullptr), KIRINO_OK);
  feed(a.get(), initial, 15000);
  auto current = snapshot(a.get());
  CHECK_EQ(view(current).services[0].components[0].id.value, original.value);
  CHECK_EQ(view(held).services[0].components[0].id.value, original.value);
}

static void finished_optional_si_cannot_relabel_an_old_pmt() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  kirino::TSObserver observer(a.get(), true);
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, pmt());
  initial.pad();
  CHECK_EQ(observer.observe(initial.bytes, 0), KIRINO_OK);
  auto programs = observer.programs();
  auto original = programs->program_content()->services[0].components[0].id;
  programs->preparing_programs = false;
  programs->initial_programs.clear();
  CHECK_EQ(kirino_analysis_finish(a.get()), KIRINO_OK);
  uint64_t offset = initial.bytes.size();
  for (unsigned version = 1; version <= 32; ++version) {
    Input next;
    next.cc[0x100] = version;
    next.add(0x100,
             version == 32 ? pmt() : section(2, 100, version & 31, 0, 0, {0xe1, 1, 0xf0, 0}));
    next.pad();
    CHECK_EQ(observer.observe(next.bytes, offset), KIRINO_END);
    offset += next.bytes.size();
  }
  auto replacement = programs->program_content()->services[0].components[0].id;
  CHECK(replacement.value != original.value);
  // Build the optional Content for the first time after the identical PMT
  // returns.
  auto old = snapshot(a.get());
  CHECK_EQ(view(old).services[0].details.ts.pmt_version, 0);
  CHECK_EQ(view(old).services[0].components[0].id.value, original.value);
  CHECK_EQ(programs->summary.components.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK(query(a.get()).finished);
}

int main() {
  paired_programs_share_one_epoch_and_release_authority();
  finished_optional_si_cannot_relabel_an_old_pmt();
  physical_intervals_and_partial_sections();
  continuous_input_exceeds_finite_budget();
  bounded_observer_and_retained_generations();
  unknown_codec_does_not_block_si();
  std::cout << "si_observer: 6/6 passed\n";
}
