// SPDX-License-Identifier: MPL-2.0
#include "clock_fixture.hpp"
#include "si/si_internal.hpp"
#include "timing/clock_map.hpp"
#include <kirino/recording.h>
using namespace clock_test;
using Origin = std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)>;

static Origin publication(KirinoAnalysis *a) {
  KirinoRecordingOrigin *p = nullptr;
  CHECK_EQ(kirino_analysis_recording_origin(a, &p), KIRINO_OK);
  return {p, kirino_recording_origin_release};
}

static void query_unobserved_is_owned_and_has_no_io() {
  auto a = analysis_clock();
  KirinoAnalysisProgress before{}, after{};
  kirino_analysis_progress(a.get(), &before);
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &v), KIRINO_OK);
  CHECK_EQ(v.state, KIRINO_RECORDING_ORIGIN_UNOBSERVED);
  CHECK(!v.media_origin.valid && !v.estimated_utc.valid);
  CHECK_EQ(v.reliability, KIRINO_RECORDING_RELIABILITY_NONE);
  auto p = publication(a.get());
  auto repeated = publication(a.get());
  CHECK_EQ(p.get(), repeated.get());
  kirino_analysis_progress(a.get(), &after);
  CHECK_EQ(before.input_bytes, after.input_bytes);
  CHECK_EQ(before.sequence, after.sequence);
  auto source = v.source.value;
  a.reset();
  CHECK_EQ(kirino_recording_origin_view(p.get())->source.value, source);
}

static void seed_rejects_foreign_source_service_and_feed_started() {
  auto producer = analysis_clock();
  auto p = publication(producer.get());
  auto foreign = analysis_clock();
  CHECK_EQ(kirino_analysis_seed_recording_origin(foreign.get(), p.get()), KIRINO_SOURCE_CHANGED);
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 101}};
  c.identity = kirino_analysis_identity(producer.get());
  auto different_service = analysis(&c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(different_service.get(), p.get()),
           KIRINO_INVALID_DATA);
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  auto consumer = analysis(&c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_OK);
  Stream s;
  s.headers();
  feed(consumer.get(), s);
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_INVALID_DATA);
  producer.reset();
  CHECK_EQ(kirino_recording_origin_view(p.get())->transport.value.ts.service_id, 100);
}

static void shared_publication_budget() {
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  c.max_snapshots = 1;
  auto a = analysis(&c);
  auto p = publication(a.get());
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &si), KIRINO_LIMIT);
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &v), KIRINO_OK);
  CHECK_EQ(v.source.value, kirino_recording_origin_view(p.get())->source.value);
}

static KirinoRecordingOriginView query(KirinoAnalysis *a) {
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a, &v), KIRINO_OK);
  return v;
}

static void late_tot_resolves_without_duration() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.pes(906000, 0x102);
  s.pcr(909000);
  feed(a.get(), s);
  auto before = query(a.get());
  CHECK(before.media_origin.valid);
  CHECK(!before.estimated_utc.valid);
  Stream more;
  more.cc = s.cc;
  more.utc();
  more.pcr(918000);
  feed(a.get(), more, s.bytes.size());
  auto v = query(a.get());
  CHECK(v.estimated_utc.valid);
  CHECK(v.head_coverage);
  CHECK_EQ(v.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(v.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(v.media_origin.value, 10050000);
  auto first = v.first_anchor_offset;
  Stream later;
  later.cc = more.cc;
  later.utc(2);
  later.pcr(927000);
  feed(a.get(), later, s.bytes.size() + more.bytes.size());
  CHECK_EQ(query(a.get()).estimated_utc.value, v.estimated_utc.value);
  CHECK_EQ(query(a.get()).first_anchor_offset, first);
  a->ts()->clocks->discontinuity();
  auto degraded = query(a.get());
  CHECK_EQ(degraded.estimated_utc.value, v.estimated_utc.value);
  CHECK_EQ(degraded.precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  CHECK(!degraded.lower_utc.valid && !degraded.upper_utc.valid);
}

static void qualified_origin_transport_matches_actual_si_including_tsid_zero() {
  for (uint16_t tsid : {42, 0}) {
    auto a = analysis_clock();
    Stream stream;
    stream.add(0, section(0, tsid, 0, 0, 0, {0, 100, 0xe1, 0}));
    stream.add(0x100, pmt());
    stream.pcr(900000);
    stream.pes(904500);
    stream.pcr(909000);
    stream.utc();
    stream.pcr(918000);
    feed(a.get(), stream);
    const auto origin = query(a.get());
    CHECK(origin.estimated_utc.valid);
    CHECK(origin.head_coverage);
    KirinoSISnapshot *raw = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &raw), KIRINO_OK);
    std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)> si(
        raw, kirino_si_snapshot_release);
    const auto *snapshot = kirino_si_snapshot_view(raw);
    CHECK_EQ(snapshot->service_count, 1u);
    const auto &actual = snapshot->services[0];
    CHECK_EQ(actual.transport.value.ts.transport_stream_id, tsid);
    CHECK_EQ(origin.service.value, actual.id.value);
    CHECK_EQ(origin.transport.kind, actual.transport.kind);
    CHECK_EQ(origin.transport.value.ts.service_id, actual.transport.value.ts.service_id);
    CHECK_EQ(origin.transport.value.ts.transport_stream_id,
             actual.transport.value.ts.transport_stream_id);
  }
}

static void interval_arithmetic_pending_and_restoration() {
  auto a = analysis_clock();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  KirinoServiceID service{v.source, 42};
  kirino::timing::HeadMediaObservation head{v.source,
                                            service,
                                            100,
                                            42,
                                            {v.source, 0x101},
                                            1,
                                            0,
                                            {100, 10, 0, true},
                                            v.continuity_identity,
                                            true};
  r.observe_head_media(head);
  kirino::timing::TOTObservation tot{
      v.source, service, 500, {100, 1, 0, true}, v.continuity_identity, true};
  r.observe_tot(tot);
  CHECK(!query(a.get()).estimated_utc.valid);
  kirino::timing::ClockRelation relation{
      v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, v.continuity_identity};
  r.observe_clock_relation(relation);
  auto before = query(a.get());
  CHECK_EQ(before.lower_utc.value, 87500000);
  CHECK_EQ(before.upper_utc.value, 88700000);
  CHECK_EQ(before.estimated_utc.value, 88100000);
  r.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  auto degraded = query(a.get());
  CHECK_EQ(degraded.estimated_utc.value, before.estimated_utc.value);
  CHECK_EQ(degraded.precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  CHECK_EQ(degraded.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK(!degraded.lower_utc.valid && !degraded.upper_utc.valid);
  r.observe_clock_relation(relation);
  CHECK_EQ(query(a.get()).precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(query(a.get()).estimated_utc.value, before.estimated_utc.value);
}

static void probe_tail_does_not_claim_head() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.pes(906000, 0x102);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s, 10000);
  auto v = query(a.get());
  CHECK(!v.media_origin.valid && !v.estimated_utc.valid);
}

static void headers_before_first_pcr_allow_media_origin() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pes(904500);
  s.pes(906000, 0x102);
  s.pcr(900000);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto v = query(a.get());
  CHECK(v.media_origin.valid && v.estimated_utc.valid);
  CHECK_EQ(v.media_origin.value, 10050000);
}

static void wrap_and_service_membership_scope() {
  for (auto stride : {188, 192, 204}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr((uint64_t(1) << 33) - 9000);
    s.pes(4500);
    s.utc();
    s.pcr(9000);
    auto bytes = wrap(s.bytes, stride);
    CHECK_EQ(kirino_analysis_feed(a.get(), bytes.data(), bytes.size(), 0), KIRINO_OK);
    CHECK(query(a.get()).estimated_utc.valid);
    CHECK(query(a.get()).media_origin.value > 90000000000LL);
  }
}

static void invalid_and_overflow_observations() {
  auto a = analysis_clock();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  KirinoServiceID service{v.source, 42};
  r.observe_head_media({v.source,
                        service,
                        101,
                        42,
                        {v.source, 0x101},
                        1,
                        0,
                        {1, 1, 0, true},
                        v.continuity_identity,
                        true});
  CHECK(!query(a.get()).media_origin.valid);
  r.observe_head_media({v.source,
                        service,
                        100,
                        42,
                        {v.source, 0x101},
                        1,
                        0,
                        {1, 1, 0, true},
                        v.continuity_identity,
                        true});
  r.observe_tot({v.source, service, 500, {100, 1, 0, false}, v.continuity_identity, true});
  CHECK(!query(a.get()).has_anchor);
  r.observe_tot({v.source, service, 500, {INT64_MAX, 1, 0, true}, v.continuity_identity, true});
  CHECK(!query(a.get()).has_anchor);
}

static void degraded_publication_restores_original_evidence_after_seed() {
  auto a = analysis_clock();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  KirinoServiceID service{v.source, 42};
  r.observe_head_media({v.source,
                        service,
                        100,
                        42,
                        {v.source, 0x101},
                        1,
                        0,
                        {10, 1, 0, true},
                        v.continuity_identity,
                        true});
  r.observe_tot({v.source, service, 500, {100, 1, 0, true}, v.continuity_identity, true});
  r.observe_clock_relation(
      {v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, v.continuity_identity});
  auto before = query(a.get());
  CHECK(before.estimated_utc.valid);
  r.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  auto p = publication(a.get());
  KirinoAnalysisConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.identity = kirino_analysis_identity(a.get());
  auto b = analysis(&config);
  CHECK_EQ(kirino_analysis_seed_recording_origin(b.get(), p.get()), KIRINO_OK);
  auto &next = b->ts()->recording_origin;
  next.observe_tot({v.source, service, 500, {100, 1, 0, true}, v.continuity_identity + 1, false});
  next.observe_clock_relation(
      {v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, v.continuity_identity + 1});
  auto restored = query(b.get());
  CHECK_EQ(restored.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(restored.estimated_utc.value, before.estimated_utc.value);
  CHECK_EQ(restored.lower_utc.value, before.lower_utc.value);
  CHECK_EQ(restored.upper_utc.value, before.upper_utc.value);
}

static void replayed_head_resolves_first_late_tot() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.pes(906000, 0x102);
  s.pcr(909000);
  feed(a.get(), s);
  auto before = query(a.get());
  CHECK(before.media_origin.valid);
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 0, nullptr), KIRINO_OK);
  Stream replay;
  replay.headers();
  replay.pcr(900000);
  replay.pes(904500);
  replay.pes(906000, 0x102);
  replay.pcr(909000);
  replay.utc();
  replay.pcr(918000);
  feed(a.get(), replay);
  auto after = query(a.get());
  CHECK_EQ(after.media_origin.value, before.media_origin.value);
  CHECK_EQ(after.origin_identity, before.origin_identity);
  CHECK(after.estimated_utc.valid);
  CHECK_EQ(after.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
}

static void first_tot_after_rolling_history_eviction() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.pes(906000, 0x102);
  for (int n = 1; n <= 4100; ++n) {
    s.pcr(900000 + n * 9000);
    s.pes(904500 + n * 9000);
  }
  s.utc();
  s.pcr(900000 + 4101 * 9000);
  feed(a.get(), s);
  auto v = query(a.get());
  CHECK(v.media_origin.valid);
  CHECK(v.estimated_utc.valid);
  CHECK_EQ(v.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
}

static Analysis analysis_assumed(KirinoTime limit = {}) {
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  c.observe_clock = true;
  c.assume_origin_continuity = true;
  c.assumed_elapsed_limit = limit;
  return analysis(&c);
}

static KirinoServiceID seek_after_head(KirinoAnalysis *a, KirinoTime head = {100, 10, 0, true}) {
  auto &r = a->ts()->recording_origin;
  auto v = query(a);
  KirinoServiceID service{v.source, 42};
  r.observe_head_media(
      {v.source, service, 100, 42, {v.source, 0x101}, 1, 0, head, v.continuity_identity, true});
  r.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  return service;
}

static void assumed_tot_after_seek_estimates_with_assumed_reliability() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  auto o = query(a.get());
  CHECK_EQ(o.lower_utc.value, 387500000);
  CHECK_EQ(o.upper_utc.value, 388700000);
  CHECK_EQ(o.estimated_utc.value, 388100000);
  CHECK_EQ(o.state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
  CHECK_EQ(o.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(o.reason, KIRINO_RECORDING_REASON_NONE);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
}

static void assumed_disabled_without_policy() {
  auto a = analysis_clock();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  auto o = query(a.get());
  CHECK(!o.estimated_utc.valid);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_NONE);
}

static void assumed_requires_media_origin() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  KirinoServiceID service{v.source, 42};
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
}

static void assumed_rejects_negative_elapsed() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation({v.source, service, 50000, {50, 10, 0, true}, {52, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
}

static void assumed_rejects_beyond_limit() {
  auto a = analysis_assumed({600, 1, 0, true});
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
}

static void assumed_aligns_across_pcr_wrap() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get(), {95443, 1, 0, true});
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {2000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {1000, 10, 0, true}, {1002, 10, 0, true}, c1});
  auto o = query(a.get());
  CHECK_EQ(o.lower_utc.value, 1899082311);
  CHECK_EQ(o.upper_utc.value, 1900282312);
  CHECK_EQ(o.estimated_utc.value, 1899682311);
}

static void only_first_tot_per_interval_is_candidate() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_tot({v.source, service, 60000, {1001, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 60000, {6233, 10, 0, true}, {6235, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  CHECK(query(a.get()).estimated_utc.valid);
}

static void stream_seek_matches_contiguous_head_estimate() {
  Stream head;
  head.headers();
  head.pcr(900000);
  head.pes(904500);
  head.pes(906000, 0x102);
  head.pcr(909000);
  Stream mid;
  mid.headers();
  mid.pcr(918000);
  mid.utc();
  mid.pcr(927000);
  auto contiguous = analysis_clock();
  feed(contiguous.get(), head);
  feed(contiguous.get(), mid, head.bytes.size());
  auto b = analysis_assumed();
  feed(b.get(), head);
  CHECK_EQ(kirino_analysis_begin_epoch(b.get(), head.bytes.size(), nullptr), KIRINO_OK);
  feed(b.get(), mid, head.bytes.size());
  auto c = query(contiguous.get()), s = query(b.get());
  CHECK_EQ(c.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(s.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK(c.estimated_utc.valid && s.estimated_utc.valid);
  CHECK_EQ(s.estimated_utc.value, c.estimated_utc.value);
  CHECK_EQ(s.lower_utc.value, c.lower_utc.value);
  CHECK_EQ(s.upper_utc.value, c.upper_utc.value);
}

static KirinoServiceID assume_base(KirinoAnalysis *a) {
  auto &r = a->ts()->recording_origin;
  auto v = query(a);
  auto service = seek_after_head(a);
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  auto o = query(a);
  CHECK_EQ(o.estimated_utc.value, 388100000);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  return service;
}

static void check_assumed_bounded(const KirinoRecordingOriginView &o) {
  CHECK_EQ(o.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK(o.lower_utc.valid && o.upper_utc.valid);
  CHECK_EQ(o.lower_utc.value, 387500000);
  CHECK_EQ(o.upper_utc.value, 388700000);
  CHECK_EQ(o.estimated_utc.value, 388100000);
}

static void assumed_rejects_unconvertible_limit() {
  auto a = analysis_assumed({600, 1, 1, true});
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c1, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
}

static void assumed_survives_seed_and_revalidates() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = assume_base(a.get());
  r.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  auto o = query(a.get());
  CHECK_EQ(o.estimated_utc.value, 388100000);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK_EQ(o.precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  CHECK(!o.lower_utc.valid && !o.upper_utc.valid);
  auto p = publication(a.get());
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  c.observe_clock = true;
  c.assume_origin_continuity = true;
  c.identity = kirino_analysis_identity(a.get());
  auto b = analysis(&c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(b.get(), p.get()), KIRINO_OK);
  CHECK_EQ(query(b.get()).reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  auto &next = b->ts()->recording_origin;
  auto c2 = v.continuity_identity + 2;
  next.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c2, false});
  next.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c2});
  check_assumed_bounded(query(b.get()));
}

static void contradict(KirinoAnalysis *a, KirinoServiceID service) {
  auto &r = a->ts()->recording_origin;
  auto v = query(a);
  auto c2 = v.continuity_identity + 2;
  r.observe_tot({v.source, service, 90000, {1000, 1, 0, true}, c2, false});
  r.observe_clock_relation(
      {v.source, service, 90000, {7223, 10, 0, true}, {7225, 10, 0, true}, c2});
}

static void check_contradicted(const KirinoRecordingOriginView &o) {
  CHECK_EQ(o.estimated_utc.value, 388100000);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED);
  CHECK_EQ(o.precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  CHECK(!o.lower_utc.valid && !o.upper_utc.valid);
  CHECK_EQ(o.reason, KIRINO_RECORDING_REASON_CONFLICT);
  CHECK_EQ(o.state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
}

static void disjoint_interval_contradicts_and_keeps_date() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = assume_base(a.get());
  contradict(a.get(), service);
  check_contradicted(query(a.get()));
  auto c3 = v.continuity_identity + 3, c4 = v.continuity_identity + 4;
  r.observe_tot({v.source, service, 70000, {1000, 1, 0, true}, c3, false});
  r.observe_clock_relation(
      {v.source, service, 70000, {6223, 10, 0, true}, {6225, 10, 0, true}, c3});
  check_contradicted(query(a.get()));
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c4, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c4});
  check_contradicted(query(a.get()));
  r.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  check_contradicted(query(a.get()));
}

static void intersecting_interval_keeps_assumed() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = assume_base(a.get());
  auto c2 = v.continuity_identity + 2;
  r.observe_tot({v.source, service, 50000, {1000, 1, 0, true}, c2, false});
  r.observe_clock_relation(
      {v.source, service, 50000, {6228, 10, 0, true}, {6230, 10, 0, true}, c2});
  check_assumed_bounded(query(a.get()));
}

static void degraded_assumed_is_not_contradicted() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = assume_base(a.get());
  auto c2 = v.continuity_identity + 2;
  r.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  r.observe_tot({v.source, service, 60000, {1000, 1, 0, true}, c2, false});
  r.observe_clock_relation(
      {v.source, service, 60000, {6223, 10, 0, true}, {6225, 10, 0, true}, c2});
  auto o = query(a.get());
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK_EQ(o.estimated_utc.value, 388100000);
}

static void replace_with_head(KirinoAnalysis *a, KirinoServiceID service) {
  auto &r = a->ts()->recording_origin;
  auto v = query(a);
  r.observe_tot({v.source, service, 500, {100, 1, 0, true}, v.continuity_identity, true});
  r.observe_clock_relation(
      {v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, v.continuity_identity});
}

static void check_head_verified(const KirinoRecordingOriginView &o) {
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(o.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(o.reason, KIRINO_RECORDING_REASON_NONE);
  CHECK_EQ(o.estimated_utc.value, 88100000);
  CHECK_EQ(o.lower_utc.value, 87500000);
  CHECK_EQ(o.upper_utc.value, 88700000);
}

static void head_verified_replaces_assumed_once() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = assume_base(a.get());
  replace_with_head(a.get(), service);
  auto o = query(a.get());
  check_head_verified(o);
  CHECK(!r.accepts_unanchored_tot());
  auto c2 = v.continuity_identity + 2;
  r.observe_tot({v.source, service, 90000, {1000, 1, 0, true}, c2, false});
  r.observe_clock_relation(
      {v.source, service, 90000, {7223, 10, 0, true}, {7225, 10, 0, true}, c2});
  auto after = query(a.get());
  check_head_verified(after);
  CHECK_EQ(after.revision, o.revision);
}

static void head_verified_replaces_contradicted() {
  auto a = analysis_assumed();
  auto service = assume_base(a.get());
  contradict(a.get(), service);
  check_contradicted(query(a.get()));
  replace_with_head(a.get(), service);
  check_head_verified(query(a.get()));
}

int main() {
  assumed_rejects_unconvertible_limit();
  assumed_survives_seed_and_revalidates();
  disjoint_interval_contradicts_and_keeps_date();
  intersecting_interval_keeps_assumed();
  degraded_assumed_is_not_contradicted();
  head_verified_replaces_assumed_once();
  head_verified_replaces_contradicted();
  assumed_tot_after_seek_estimates_with_assumed_reliability();
  assumed_disabled_without_policy();
  assumed_requires_media_origin();
  assumed_rejects_negative_elapsed();
  assumed_rejects_beyond_limit();
  assumed_aligns_across_pcr_wrap();
  only_first_tot_per_interval_is_candidate();
  stream_seek_matches_contiguous_head_estimate();
  replayed_head_resolves_first_late_tot();
  first_tot_after_rolling_history_eviction();
  query_unobserved_is_owned_and_has_no_io();
  seed_rejects_foreign_source_service_and_feed_started();
  shared_publication_budget();
  late_tot_resolves_without_duration();
  qualified_origin_transport_matches_actual_si_including_tsid_zero();
  interval_arithmetic_pending_and_restoration();
  probe_tail_does_not_claim_head();
  headers_before_first_pcr_allow_media_origin();
  wrap_and_service_membership_scope();
  invalid_and_overflow_observations();
  degraded_publication_restores_original_evidence_after_seed();
}
