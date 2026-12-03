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

// A TOT anchors the second it names: [TOT, TOT + 1 s).
static kirino::timing::UTCAnchorObservation tot(KirinoSourceID source, KirinoServiceID service,
                                                uint64_t offset, KirinoTime utc,
                                                uint64_t continuity, bool head) {
  const KirinoTime upper{utc.value == INT64_MAX ? INT64_MAX : utc.value + 1, utc.timescale,
                         utc.epoch, utc.valid};
  return {source, service, offset, utc, upper, continuity, head, {1, 1, 0, true}};
}

static KirinoServiceTransportView ts(uint16_t service_id, uint16_t transport_stream_id) {
  return {KIRINO_TRANSPORT_TS, {.ts = {transport_stream_id, service_id}}};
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
  CHECK(v.anchor_resolution.valid);
  CHECK_EQ(v.anchor_resolution.value, 1);
  CHECK_EQ(v.anchor_resolution.timescale, 1);
  CHECK_EQ(v.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(v.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(v.media_origin.value, 10050000);
  auto first = v.first_anchor_offset;
  Stream later;
  later.cc = more.cc;
  later.utc(2);
  later.pcr(927000);
  feed(a.get(), later, uint64_t(s.bytes.size()) + more.bytes.size());
  CHECK_EQ(query(a.get()).estimated_utc.value, v.estimated_utc.value);
  CHECK_EQ(query(a.get()).first_anchor_offset, first);
  a->ts()->clocks->discontinuity();
  auto degraded = query(a.get());
  CHECK_EQ(degraded.estimated_utc.value, v.estimated_utc.value);
  CHECK_EQ(degraded.precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  CHECK(!degraded.lower_utc.valid && !degraded.upper_utc.valid);
}

static void section_data_faults_do_not_invalidate_recording_start(uint8_t section_type) {
  for (int fault = 0; fault < 4; ++fault) {
    auto a = analysis_clock();
    Stream s;
    s.add(0, pat());
    s.add(0x100, section(2, 100, 0, 0, 0,
                         {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0,
                          section_type, 0xe1, 3, 0xf0, 0}));
    s.pcr(900000);
    s.pes(904500);
    if (fault == 0) {
      s.pcr(900000, 0, true, 0x103);
    } else {
      s.add(0x103, section(0x3b, 1, 0, 0, 0, {}));
      if (fault == 1)
        ++s.cc[0x103];
      const auto offset = s.bytes.size();
      s.add(0x103, section(0x3b, 1, 1, 0, 0, {}));
      if (fault == 2)
        s.bytes[offset + 1] |= 0x80;
      if (fault == 3)
        s.bytes[offset + 3] |= 0x80;
    }
    s.pes(906000, 0x102);
    s.pcr(909000);
    s.utc();
    s.pcr(918000);
    feed(a.get(), s);
    const auto v = query(a.get());
    CHECK(v.media_origin.valid);
    CHECK_EQ(v.media_origin.value, 10050000);
    CHECK(v.estimated_utc.valid);
    CHECK_EQ(v.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
    CHECK_EQ(v.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  }
}

static void section_data_pcr_pid_still_invalidates_recording_start(uint8_t section_type) {
  auto a = analysis_clock();
  Stream s;
  s.add(0, pat());
  s.add(0x100, section(2, 100, 0, 0, 0,
                       {0xe1, 3, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, section_type, 0xe1, 3, 0xf0, 0}));
  s.pcr(900000, 0, false, 0x103);
  s.pes(904500);
  s.pcr(909000, 0, true, 0x103);
  s.utc();
  s.pcr(918000, 0, false, 0x103);
  feed(a.get(), s);
  const auto v = query(a.get());
  CHECK(v.media_origin.valid);
  CHECK(!v.estimated_utc.valid);
  CHECK_EQ(v.reason, KIRINO_RECORDING_REASON_CONTINUITY_LOST);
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
  kirino::timing::HeadMediaObservation head{
      v.source, service, ts(100, 42),        {v.source, 0x101},
      1,        0,       {100, 10, 0, true}, v.continuity_identity,
      true};
  r.observe_head_media(head);
  r.observe_utc_anchor(tot(v.source, service, 500, {100, 1, 0, true}, v.continuity_identity, true));
  CHECK(!query(a.get()).estimated_utc.valid);
  kirino::timing::ClockRelation relation{
      v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, v.continuity_identity};
  r.observe_clock_relation(relation);
  auto before = query(a.get());
  CHECK_EQ(before.lower_utc.value, 87500000);
  CHECK_EQ(before.upper_utc.value, 88700000);
  CHECK_EQ(before.estimated_utc.value, 88100000);
  CHECK_EQ(before.anchor_resolution.value, 1);
  CHECK_EQ(before.anchor_resolution.timescale, 1);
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
                        ts(101, 42),
                        {v.source, 0x101},
                        1,
                        0,
                        {1, 1, 0, true},
                        v.continuity_identity,
                        true});
  CHECK(!query(a.get()).media_origin.valid);
  r.observe_head_media({v.source,
                        service,
                        ts(100, 42),
                        {v.source, 0x101},
                        1,
                        0,
                        {1, 1, 0, true},
                        v.continuity_identity,
                        true});
  r.observe_utc_anchor(
      tot(v.source, service, 500, {100, 1, 0, false}, v.continuity_identity, true));
  CHECK(!query(a.get()).has_anchor);
  r.observe_utc_anchor(
      tot(v.source, service, 500, {INT64_MAX, 1, 0, true}, v.continuity_identity, true));
  CHECK(!query(a.get()).has_anchor);
}

static void degraded_publication_restores_original_evidence_after_seed() {
  auto a = analysis_clock();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  KirinoServiceID service{v.source, 42};
  r.observe_head_media({v.source,
                        service,
                        ts(100, 42),
                        {v.source, 0x101},
                        1,
                        0,
                        {10, 1, 0, true},
                        v.continuity_identity,
                        true});
  r.observe_utc_anchor(tot(v.source, service, 500, {100, 1, 0, true}, v.continuity_identity, true));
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
  next.observe_utc_anchor(
      tot(v.source, service, 500, {100, 1, 0, true}, v.continuity_identity + 1, false));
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
  for (uint64_t n = 1; n <= 4100; ++n) {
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
      {v.source, service, ts(100, 42), {v.source, 0x101}, 1, 0, head, v.continuity_identity, true});
  r.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  return service;
}

static void assumed_tot_after_seek_estimates_with_assumed_reliability() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
  r.observe_clock_relation({v.source, service, 50000, {50, 10, 0, true}, {52, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
}

static void assumed_rejects_beyond_limit() {
  auto a = analysis_assumed({600, 1, 0, true});
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {2000, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
  r.observe_utc_anchor(tot(v.source, service, 60000, {1001, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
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
  next.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c2, false));
  next.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c2});
  check_assumed_bounded(query(b.get()));
}

static void contradict(KirinoAnalysis *a, KirinoServiceID service) {
  auto &r = a->ts()->recording_origin;
  auto v = query(a);
  auto c2 = v.continuity_identity + 2;
  r.observe_utc_anchor(tot(v.source, service, 90000, {1000, 1, 0, true}, c2, false));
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
  r.observe_utc_anchor(tot(v.source, service, 70000, {1000, 1, 0, true}, c3, false));
  r.observe_clock_relation(
      {v.source, service, 70000, {6223, 10, 0, true}, {6225, 10, 0, true}, c3});
  check_contradicted(query(a.get()));
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c4, false));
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
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c2, false));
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
  r.observe_utc_anchor(tot(v.source, service, 60000, {1000, 1, 0, true}, c2, false));
  r.observe_clock_relation(
      {v.source, service, 60000, {6223, 10, 0, true}, {6225, 10, 0, true}, c2});
  auto o = query(a.get());
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK_EQ(o.estimated_utc.value, 388100000);
}

// A seek back to the head opens a new interval, so the head is re-read under a new identity.
static uint64_t head_again(KirinoAnalysis *a, KirinoServiceID service) {
  auto &r = a->ts()->recording_origin;
  auto v = query(a);
  auto head = (v.origin_identity << 32) | 5;
  r.observe_head_media(
      {v.source, service, ts(100, 42), {v.source, 0x101}, 1, 0, {100, 10, 0, true}, head, true});
  r.observe_utc_anchor(tot(v.source, service, 500, {100, 1, 0, true}, head, true));
  return head;
}

static void replace_with_head(KirinoAnalysis *a, KirinoServiceID service) {
  auto head = head_again(a, service);
  auto v = query(a);
  a->ts()->recording_origin.observe_clock_relation(
      {v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, head});
}

static void check_head_verified(const KirinoRecordingOriginView &o) {
  CHECK_EQ(o.state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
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
  CHECK(!r.accepts_unanchored_anchor());
  auto c2 = v.continuity_identity + 2;
  r.observe_utc_anchor(tot(v.source, service, 90000, {1000, 1, 0, true}, c2, false));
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

static void head_tot_before_relation_keeps_assumed() {
  auto a = analysis_assumed();
  auto service = assume_base(a.get());
  auto head = head_again(a.get(), service);
  auto o = query(a.get());
  CHECK_EQ(o.state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
  CHECK_EQ(o.reason, KIRINO_RECORDING_REASON_NONE);
  check_assumed_bounded(o);
  a->ts()->recording_origin.observe_clock_relation(
      {o.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, head});
  check_head_verified(query(a.get()));
}

static Stream stream_head(bool tot) {
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.pes(906000, 0x102);
  s.pcr(909000);
  if (tot) {
    s.utc();
    s.pcr(918000);
  }
  return s;
}

static Analysis seeded(KirinoAnalysis *producer, const KirinoRecordingOrigin *p,
                       bool assumed = true) {
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  c.observe_clock = true;
  c.assume_origin_continuity = assumed;
  c.identity = kirino_analysis_identity(producer);
  auto b = analysis(&c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(b.get(), p), KIRINO_OK);
  return b;
}

// Head without a TOT, then a seek into the middle that yields an assumed estimate.
static Analysis assumed_after_stream_seek() {
  auto head = stream_head(false);
  Stream mid;
  mid.headers();
  mid.pcr(918000);
  mid.utc();
  mid.pcr(927000);
  auto a = analysis_assumed();
  feed(a.get(), head);
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), head.bytes.size(), nullptr), KIRINO_OK);
  feed(a.get(), mid, head.bytes.size());
  CHECK_EQ(query(a.get()).reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  return a;
}

static KirinoRecordingOriginView head_estimate() {
  auto control = analysis_clock();
  auto s = stream_head(true);
  feed(control.get(), s);
  auto o = query(control.get());
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  return o;
}

static void check_matches_head(const KirinoRecordingOriginView &o,
                               const KirinoRecordingOriginView &head) {
  CHECK_EQ(o.state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(o.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(o.estimated_utc.value, head.estimated_utc.value);
  CHECK_EQ(o.lower_utc.value, head.lower_utc.value);
  CHECK_EQ(o.upper_utc.value, head.upper_utc.value);
}

static void stream_seek_back_replaces_assumed_with_head() {
  auto expected = head_estimate();
  auto a = assumed_after_stream_seek();
  CHECK(query(a.get()).estimated_utc.value != expected.estimated_utc.value);
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 0, nullptr), KIRINO_OK);
  auto replay = stream_head(true);
  feed(a.get(), replay);
  check_matches_head(query(a.get()), expected);
}

static void seeded_worker_head_replaces_assumed() {
  auto expected = head_estimate();
  auto a = assumed_after_stream_seek();
  auto p = publication(a.get());
  auto b = seeded(a.get(), p.get());
  CHECK_EQ(query(b.get()).reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  auto replay = stream_head(true);
  feed(b.get(), replay);
  check_matches_head(query(b.get()), expected);
}

static void head_replaced_publication_keeps_head_revalidation() {
  auto a = analysis_assumed();
  auto v = query(a.get());
  auto service = assume_base(a.get());
  replace_with_head(a.get(), service);
  auto verified = query(a.get());
  check_head_verified(verified);
  auto p = publication(a.get());
  CHECK(!p->assumed_anchor_utc.valid);
  // A head re-read in yet another interval does not move the verified interval.
  a->ts()->recording_origin.observe_head_media({v.source,
                                                service,
                                                ts(100, 42),
                                                {v.source, 0x101},
                                                1,
                                                0,
                                                {100, 10, 0, true},
                                                (v.origin_identity << 32) | 6,
                                                true});
  CHECK_EQ(query(a.get()).continuity_identity, verified.continuity_identity);
  auto b = seeded(a.get(), p.get());
  auto &next = b->ts()->recording_origin;
  CHECK(!next.accepts_unanchored_anchor());
  next.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  CHECK_EQ(query(b.get()).precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  auto c9 = (v.origin_identity << 32) | 9;
  next.observe_utc_anchor(tot(v.source, service, 500, {100, 1, 0, true}, c9, false));
  next.observe_clock_relation({v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, c9});
  check_head_verified(query(b.get()));
}

static void assumed_publication_carries_its_anchor() {
  auto a = analysis_assumed();
  auto v = query(a.get());
  auto service = assume_base(a.get());
  auto p = publication(a.get());
  CHECK(p->assumed_anchor_utc.valid);
  CHECK_EQ(p->assumed_anchor_offset, 50000u);
  CHECK_EQ(p->established_lower.value, 387500000);
  CHECK_EQ(p->established_upper.value, 388700000);
  auto b = seeded(a.get(), p.get());
  auto &next = b->ts()->recording_origin;
  next.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  auto c9 = (v.origin_identity << 32) | 9;
  next.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c9, false));
  next.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c9});
  check_assumed_bounded(query(b.get()));
}

// P = 2^33 / 90 kHz = 858993459200/9 us = 95443.717688... s; P/2 = 47721.86 s.
// Head origin 10 s. The relation's raw PCR range is [72010.0, 72010.2] s with no wrap, so the true
// elapsed range is [72000.0, 72000.2] s (20 h). Its midpoint is 72000.1 s > P/2 after the origin,
// so the nearest cycle is k0 = round((10 - 72010.1) / P) = -1, which gives a negative elapsed time.
// With the 24 h limit, k in {-2, -1, 0}: -2 and -1 are negative, 0 gives [72000.0, 72000.2] s
// within [0, 86400] s, so k = 0 is the only choice. With TOT 100000 s:
//   lower  = 100000 - 72010.2 + 10 = 27999.8 s  = 27999800000 us
//   upper  = 100001 - 72010.0 + 10 = 28001.0 s  = 28001000000 us
//   middle = lower + (upper - lower) / 2 = 27999.8 + 0.6 = 28000.4 s = 28000400000 us
static void assumed_late_elapsed_within_limit() {
  auto a = analysis_assumed({86400, 1, 0, true});
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_utc_anchor(tot(v.source, service, 50000, {100000, 1, 0, true}, c1, false));
  r.observe_clock_relation(
      {v.source, service, 50000, {720100, 10, 0, true}, {720102, 10, 0, true}, c1});
  auto o = query(a.get());
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK_EQ(o.lower_utc.value, 27999800000);
  CHECK_EQ(o.upper_utc.value, 28001000000);
  CHECK_EQ(o.estimated_utc.value, 28000400000);
}

// The same relation without a limit keeps the nearest cycle k0 = -1, whose elapsed range is
// [72000.0 - P, 72000.2 - P] s, about -23443.7 s, so it is rejected. This is the known limit:
// without a known duration only elapsed times below P/2 (about 13.26 h) are available.
static void assumed_late_elapsed_without_limit_is_unavailable() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get());
  auto c1 = v.continuity_identity + 1;
  r.observe_utc_anchor(tot(v.source, service, 50000, {100000, 1, 0, true}, c1, false));
  r.observe_clock_relation(
      {v.source, service, 50000, {720100, 10, 0, true}, {720102, 10, 0, true}, c1});
  CHECK(!query(a.get()).estimated_utc.valid);
}

// Head origin 36000 s (10 h). The TOT is about 20 h later, so its PCR wrapped once:
// raw range [12556.2823, 12556.4823] s = [12556282300, 12556482300] us.
// Midpoint 12556382300 us; k0 = round((36000000000 - 12556382300) / P) = round(0.2456) = 0, which
// gives a negative elapsed time. With the 24 h limit, k in {-1, 0, 1}: only k = 1 qualifies.
// k = 1 shifts lo by floor(P) = 95443717688 us and hi by ceil(P) = 95443717689 us:
//   aligned = [107999999988, 108000199989] us, elapsed = [71999999988, 72000199989] us <= 86400 s.
// With TOT 100000 s:
//   lower  = 100000000000 - 108000199989 + 36000000000 = 27999800011 us
//   upper  = 100001000000 - 107999999988 + 36000000000 = 28001000012 us
//   middle = 27999800011 + 1200001 / 2 = 27999800011 + 600000 = 28000400011 us
static void assumed_late_elapsed_across_wrap_within_limit() {
  auto a = analysis_assumed({86400, 1, 0, true});
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = seek_after_head(a.get(), {36000, 1, 0, true});
  auto c1 = v.continuity_identity + 1;
  r.observe_utc_anchor(tot(v.source, service, 50000, {100000, 1, 0, true}, c1, false));
  r.observe_clock_relation(
      {v.source, service, 50000, {125562823, 10000, 0, true}, {125564823, 10000, 0, true}, c1});
  auto o = query(a.get());
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK_EQ(o.lower_utc.value, 27999800011);
  CHECK_EQ(o.upper_utc.value, 28001000012);
  CHECK_EQ(o.estimated_utc.value, 28000400011);
}

static void second_seed_replaces_first() {
  auto a = analysis_assumed();
  auto service = assume_base(a.get());
  auto assumed = publication(a.get());
  CHECK(assumed->assumed_anchor_utc.valid);
  replace_with_head(a.get(), service);
  check_head_verified(query(a.get()));
  auto verified = publication(a.get());
  auto pending_source = seeded(a.get(), assumed.get(), false);
  CHECK_EQ(kirino_analysis_seed_recording_origin(pending_source.get(), verified.get()), KIRINO_OK);
  CHECK(!pending_source->ts()->recording_origin.accepts_unanchored_anchor());
  // A pending publication has no head-verified reliability to hide stale assumed state.
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  c.observe_clock = true;
  c.identity = kirino_analysis_identity(a.get());
  auto producer = analysis(&c);
  seek_after_head(producer.get());
  auto pending = publication(producer.get());
  CHECK(!kirino_recording_origin_view(pending.get())->estimated_utc.valid);
  auto b = seeded(a.get(), assumed.get(), false);
  CHECK_EQ(kirino_analysis_seed_recording_origin(b.get(), pending.get()), KIRINO_OK);
  CHECK(!b->ts()->recording_origin.accepts_unanchored_anchor());
}

static void malformed_head_relation_keeps_assumed() {
  auto a = analysis_assumed();
  auto service = assume_base(a.get());
  auto head = head_again(a.get(), service);
  auto v = query(a.get());
  a->ts()->recording_origin.observe_clock_relation(
      {v.source, service, 500, {225, 10, 0, true}, {223, 10, 0, true}, head});
  auto o = query(a.get());
  check_assumed_bounded(o);
  CHECK_EQ(o.reason, KIRINO_RECORDING_REASON_NONE);
}

static void reobserved_assumed_anchor_holds_its_interval() {
  auto a = analysis_assumed();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  auto service = assume_base(a.get());
  auto c2 = v.continuity_identity + 2;
  r.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c2, false));
  r.observe_utc_anchor(tot(v.source, service, 60000, {1001, 1, 0, true}, c2, false));
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c2});
  check_assumed_bounded(query(a.get()));
}

static void stream_seek_without_policy_has_no_estimate() {
  auto head = stream_head(false);
  Stream mid;
  mid.headers();
  mid.pcr(918000);
  mid.utc();
  mid.pcr(927000);
  auto b = analysis_clock();
  feed(b.get(), head);
  CHECK_EQ(kirino_analysis_begin_epoch(b.get(), head.bytes.size(), nullptr), KIRINO_OK);
  feed(b.get(), mid, head.bytes.size());
  auto o = query(b.get());
  CHECK(o.media_origin.valid);
  CHECK(!o.estimated_utc.valid);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_NONE);
}

static void utc_anchor_width_sets_bounds() {
  auto a = analysis_clock();
  auto &r = a->ts()->recording_origin;
  auto v = query(a.get());
  KirinoServiceID service{v.source, 42};
  r.observe_head_media({v.source,
                        service,
                        ts(100, 42),
                        {v.source, 0x101},
                        1,
                        0,
                        {100, 10, 0, true},
                        v.continuity_identity,
                        true});
  r.observe_utc_anchor({v.source,
                        service,
                        500,
                        {100000000, 1000000, 0, true},
                        {100250000, 1000000, 0, true},
                        v.continuity_identity,
                        true});
  r.observe_clock_relation(
      {v.source, service, 500, {223, 10, 0, true}, {225, 10, 0, true}, v.continuity_identity});
  auto o = query(a.get());
  CHECK_EQ(o.lower_utc.value, 87500000);
  CHECK_EQ(o.upper_utc.value, 87950000);
  CHECK_EQ(o.estimated_utc.value, 87725000);
  CHECK(o.anchor_resolution.valid);
  CHECK_EQ(o.anchor_resolution.epoch, 0u);
  CHECK_EQ(o.anchor_resolution.timescale, 1000000);
  CHECK_EQ(o.anchor_resolution.value, 250000);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
}

// The same preparation as analysis_assumed, on a state that does not align timestamp cycles.
static void without_timestamp_cycle(KirinoAnalysis *a, kirino::timing::RecordingOriginState &r) {
  r.initialize(a->ts()->summary.observation, ts(100, 0), a->ts()->budget, {true, {}, false});
}

static void assumed_without_timestamp_cycle_rejects_negative() {
  auto a = analysis_assumed();
  auto v = query(a.get());
  kirino::timing::RecordingOriginState r;
  without_timestamp_cycle(a.get(), r);
  KirinoServiceID service{v.source, 42};
  auto c1 = v.continuity_identity + 1;
  r.observe_head_media({v.source,
                        service,
                        ts(100, 42),
                        {v.source, 0x101},
                        1,
                        0,
                        {95443, 1, 0, true},
                        v.continuity_identity,
                        true});
  r.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  r.observe_utc_anchor(tot(v.source, service, 50000, {2000, 1, 0, true}, c1, false));
  r.observe_clock_relation(
      {v.source, service, 50000, {1000, 10, 0, true}, {1002, 10, 0, true}, c1});
  CHECK(!r.view().estimated_utc.valid);
}

static void assumed_without_timestamp_cycle_estimates_exactly() {
  auto a = analysis_assumed();
  auto v = query(a.get());
  kirino::timing::RecordingOriginState r;
  without_timestamp_cycle(a.get(), r);
  KirinoServiceID service{v.source, 42};
  auto c1 = v.continuity_identity + 1;
  r.observe_head_media({v.source,
                        service,
                        ts(100, 42),
                        {v.source, 0x101},
                        1,
                        0,
                        {100, 10, 0, true},
                        v.continuity_identity,
                        true});
  r.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  r.observe_utc_anchor(tot(v.source, service, 50000, {1000, 1, 0, true}, c1, false));
  r.observe_clock_relation(
      {v.source, service, 50000, {6223, 10, 0, true}, {6225, 10, 0, true}, c1});
  const auto &o = r.view();
  CHECK_EQ(o.lower_utc.value, 387500000);
  CHECK_EQ(o.upper_utc.value, 388700000);
  CHECK_EQ(o.estimated_utc.value, 388100000);
  CHECK_EQ(o.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
}

int main() {
  for (uint8_t type : {0x05, 0x0d, 0x13}) {
    section_data_faults_do_not_invalidate_recording_start(type);
    section_data_pcr_pid_still_invalidates_recording_start(type);
  }
  utc_anchor_width_sets_bounds();
  assumed_without_timestamp_cycle_rejects_negative();
  assumed_without_timestamp_cycle_estimates_exactly();
  second_seed_replaces_first();
  malformed_head_relation_keeps_assumed();
  reobserved_assumed_anchor_holds_its_interval();
  stream_seek_without_policy_has_no_estimate();
  assumed_late_elapsed_within_limit();
  assumed_late_elapsed_without_limit_is_unavailable();
  assumed_late_elapsed_across_wrap_within_limit();
  assumed_publication_carries_its_anchor();
  head_replaced_publication_keeps_head_revalidation();
  head_tot_before_relation_keeps_assumed();
  stream_seek_back_replaces_assumed_with_head();
  seeded_worker_head_replaces_assumed();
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
