// SPDX-License-Identifier: MPL-2.0
#include "si/si_work.hpp"
#include "si_fixture.hpp"
#include <iostream>
using namespace si_test;
using kirino::analysis::work_counts;

static KirinoAcquisitionSummary query(KirinoAnalysis *a) {
  KirinoAcquisitionSummary q{};
  CHECK_EQ(kirino_analysis_query(a, &q), KIRINO_OK);
  return q;
}

static Snapshot typed(KirinoAnalysis *a, uint32_t flags = 0) {
  KirinoSISnapshot *s = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a, flags, &s), KIRINO_OK);
  return {s, kirino_si_snapshot_release};
}

static void repeated_sections_and_queries() {
  auto a = analysis();
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, pmt());
  initial.add(0x11, sdt());
  initial.add(0x12, eit());
  initial.add(0x12, eit(1));
  initial.add(0x14, tot());
  feed(a.get(), initial);
  auto first = typed(a.get());
  auto raw = typed(a.get(), KIRINO_SNAPSHOT_RAW);
  CHECK_EQ(view(first).section_count, 0);
  CHECK_EQ(view(raw).section_count, 6);
  auto before = query(a.get());
  CHECK_EQ(before.events.state, KIRINO_ACQUISITION_AVAILABLE);
  auto counts = work_counts;
  CHECK_GT(counts.parse, 0);
  CHECK_GT(counts.text_decode, 0);
  CHECK_GT(counts.raw_copy, 0);
  uint64_t offset = initial.bytes.size();
  for (unsigned n = 0; n < 10000; ++n) {
    Input duplicate;
    duplicate.cc[0x12] = uint8_t(2 + n);
    duplicate.add(0x12, eit(1));
    feed(a.get(), duplicate, offset);
    offset += 188;
    auto q = query(a.get());
    CHECK_EQ(q.content_revision, before.content_revision);
    CHECK_EQ(q.state_revision, before.state_revision);
    auto unchanged = typed(a.get(), n % 2 ? KIRINO_SNAPSHOT_RAW : 0);
    CHECK_EQ(view(unchanged).events, view(first).events);
  }
  CHECK_EQ(work_counts.parse, counts.parse);
  CHECK_EQ(work_counts.text_decode, counts.text_decode);
  CHECK_EQ(work_counts.raw_copy, counts.raw_copy);
  CHECK_EQ(work_counts.collection_build, counts.collection_build);
  KirinoAnalysisProgress p{};
  CHECK_EQ(kirino_analysis_progress(a.get(), &p), KIRINO_OK);
  CHECK_EQ(p.input_bytes, offset);
  // Same version, different CRC-valid bytes is a conflict, not a replacement.
  Input conflict;
  conflict.cc[0x11] = 1;
  conflict.add(0x11, sdt(0, {0x0e, 'X'}));
  feed(a.get(), conflict, offset);
  CHECK_EQ(query(a.get()).content_revision, before.content_revision);
  CHECK_GT(query(a.get()).state_revision, before.state_revision);
  auto retained = typed(a.get());
  a.reset();
  CHECK_EQ(view(first).events[0].event_id, 1000);
  CHECK_EQ(view(retained).services[0].name.raw[1], 'A');
}

static void identities_and_snapshot_quota() {
  KirinoSourceIdentity *owner = nullptr;
  CHECK_EQ(kirino_source_identity_create(&owner), KIRINO_OK);
  KirinoAnalysisConfig config{};
  config.identity = owner;
  config.max_snapshots = 1;
  auto a = analysis(&config);
  auto b = analysis(&config);
  kirino_source_identity_release(owner);
  auto qa = query(a.get()), qb = query(b.get());
  CHECK_EQ(qa.observation.source.value, qb.observation.source.value);
  CHECK(qa.observation.acquisition_epoch != qb.observation.acquisition_epoch);
  CHECK_EQ(qa.content_revision, qb.content_revision);
  auto s = typed(a.get());
  KirinoSISnapshot *excess = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &excess), KIRINO_LIMIT);
  CHECK(!excess);
  CHECK_EQ(kirino_analysis_finish(a.get()), KIRINO_OK);
  CHECK_EQ(view(s).service_count, 0);
  s.reset();
  auto next = typed(a.get());
  CHECK(view(next).finished);
}

static void parsed_budget_preserves_snapshot() {
  KirinoAnalysisConfig config{};
  config.max_parsed_bytes = 128;
  auto a = analysis(&config);
  auto old = typed(a.get());
  Input i;
  i.add(0x11, sdt());
  i.pad();
  CHECK_EQ(kirino_analysis_feed(a.get(), i.bytes.data(), i.bytes.size(), 0), KIRINO_LIMIT);
  CHECK_EQ(view(old).service_count, 0);
}

static void clock_observation_reuses_content() {
  auto a = analysis();
  Input i;
  i.add(0x14, tot());
  auto later = tdt();
  later[5] = 0x10;
  i.add(0x14, later);
  i.pad();
  feed(a.get(), i);
  auto initial = typed(a.get());
  CHECK_EQ(view(initial).broadcast_time.value, 3600);
  auto counts = work_counts;
  Input repeat;
  repeat.cc[0x14] = 2;
  auto expected = repeat.add(0x14, tot()) + i.bytes.size();
  feed(a.get(), repeat, i.bytes.size());
  auto next = typed(a.get());
  CHECK_EQ(view(next).broadcast_time.value, 0);
  CHECK_EQ(view(initial).broadcast_time.value, 3600);
  CHECK_EQ(work_counts.parse, counts.parse);
  CHECK_EQ(work_counts.text_decode, counts.text_decode);
  CHECK_EQ(work_counts.raw_copy, counts.raw_copy);
  CHECK_EQ(work_counts.collection_build, counts.collection_build);
  KirinoAnalysisProgress p{};
  CHECK_EQ(kirino_analysis_progress(a.get(), &p), KIRINO_OK);
  CHECK_EQ(p.clock_observed_offset, expected);
  CHECK_GT(p.clock_observation_sequence, 0);
}

static void invalid_is_not_a_conflict() {
  auto a = analysis();
  Input i;
  i.add(0x11, sdt());
  i.pad();
  feed(a.get(), i);
  Input bad;
  auto wire = sdt();
  wire.resize(wire.size() - 4);
  wire[17] = 250; // Descriptor overrun, with a valid outer extent and CRC.
  checksum(wire);
  bad.cc[0x11] = 1;
  bad.add(0x11, wire);
  feed(a.get(), bad, i.bytes.size());
  auto q = query(a.get());
  CHECK(q.services.reasons & KIRINO_ACQUISITION_REASON_INVALID);
  CHECK(!(q.services.reasons & KIRINO_ACQUISITION_REASON_CONFLICT));
  Input valid;
  valid.cc[0x11] = 2;
  valid.add(0x11, sdt());
  feed(a.get(), valid, uint64_t(i.bytes.size()) + bad.bytes.size());
  CHECK_EQ(query(a.get()).services.state, KIRINO_ACQUISITION_AVAILABLE);
}

static KirinoAnalysisProgress progress(KirinoAnalysis *a) {
  KirinoAnalysisProgress p{};
  CHECK_EQ(kirino_analysis_progress(a, &p), KIRINO_OK);
  return p;
}

static void storage_budget_and_old_generations() {
  auto a = analysis();
  auto empty = typed(a.get());
  size_t baseline = progress(a.get()).snapshot_bytes;
  KirinoAnalysisConfig c{};
  c.max_snapshot_bytes = baseline;
  auto limited = analysis(&c);
  auto retained = typed(limited.get());
  KirinoSISnapshot *refused = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(limited.get(), 0, &refused), KIRINO_LIMIT);
  CHECK(!refused);
  CHECK(!query(limited.get()).finished);
  Input i;
  i.add(0, pat());
  i.add(0x100, pmt());
  i.add(0x11, sdt());
  feed(a.get(), i);
  auto old = typed(a.get());
  auto initial = progress(a.get());
  Input next;
  next.cc[0x11] = 1;
  next.add(0x11, sdt(1, {0x0e, 'Z'}));
  feed(a.get(), next, i.bytes.size());
  auto current = typed(a.get());
  auto both = progress(a.get());
  CHECK_GT(both.retained_wire_bytes, initial.retained_wire_bytes);
  CHECK_GT(both.retained_parsed_bytes, initial.retained_parsed_bytes);
  CHECK_EQ(view(old).services[0].name.raw[1], 'A');
  old.reset();
  auto released = progress(a.get());
  CHECK(released.retained_parsed_bytes < both.retained_parsed_bytes);
  CHECK(released.retained_wire_bytes < both.retained_wire_bytes);
  CHECK_EQ(view(current).services[0].name.raw[1], 'Z');
}

static void maximum_descriptor_and_service_storage() {
  auto a = analysis();
  Bytes payload{0, 42, 0, 7, 0, 0x4e};
  u16(payload, 123);
  payload.insert(payload.end(), {0x9e, 0x8b, 0x09, 0, 0, 0, 0x30, 0});
  const size_t descriptor_bytes = 250 * 3;
  payload.push_back(uint8_t(0x80 | (descriptor_bytes >> 8)));
  payload.push_back(uint8_t(descriptor_bytes));
  for (size_t n = 0; n < 250; ++n)
    payload.insert(payload.end(), {0xee, 1, uint8_t(n)});
  Input i;
  i.add(0x12, section(0x4e, 100, 0, 0, 0, payload));
  Bytes services{0, 7, 0xff};
  for (uint16_t sid = 1; sid <= 256; ++sid) {
    u16(services, sid);
    services.insert(services.end(), {0xff, 0x80, 5, 0x48, 3, 1, 0, 0});
  }
  i.add(0x11, section(0x42, 42, 0, 0, 0, services));
  feed(a.get(), i);
  auto s = typed(a.get(), KIRINO_SNAPSHOT_RAW);
  auto p = progress(a.get());
  CHECK_EQ(view(s).event_count, 1);
  CHECK_EQ(query(a.get()).services.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_GT(p.retained_parsed_bytes, 0);
  CHECK_LE(p.retained_parsed_bytes, 4 * 1024 * 1024);
  std::cout << "synthetic peak: wire=" << p.retained_wire_bytes
            << " parsed=" << p.retained_parsed_bytes << " storage=" << p.snapshot_bytes << '\n';
}

int main() {
  repeated_sections_and_queries();
  identities_and_snapshot_quota();
  parsed_budget_preserves_snapshot();
  clock_observation_reuses_content();
  invalid_is_not_a_conflict();
  storage_budget_and_old_generations();
  maximum_descriptor_and_service_storage();
  std::cout << "si_incremental: 7/7 passed\n";
}
