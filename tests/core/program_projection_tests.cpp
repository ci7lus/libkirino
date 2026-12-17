// SPDX-License-Identifier: MPL-2.0
#include "clock_fixture.hpp"
#include "timing/clock_map.hpp"
#include <iostream>
using namespace clock_test;
using Projection =
    std::unique_ptr<KirinoProgramProjection, decltype(&kirino_program_projection_release)>;

static Projection project_point(KirinoSISnapshot *si, KirinoClockSnapshot *clock, size_t index,
                                KirinoClockPublication *compact = nullptr) {
  const auto &point = kirino_clock_snapshot_view(clock)->points[index];
  KirinoProgramProjection *out = nullptr;
  auto status =
      compact ? kirino_program_project_publication(si, compact, point.service, point.stamp, &out)
              : kirino_program_project(si, clock, point.service, point.stamp, &out);
  CHECK_EQ(status, KIRINO_OK);
  CHECK(out);
  return {out, kirino_program_projection_release};
}

static void reordered_pes_use_presentation_time_for_program_applicability() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(918000);
  s.program();
  s.utc();
  s.pcr(909000);
  s.pes(913500);
  s.pes(922500);
  s.pcr(927000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  KirinoClockPublication *compact = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(a.get(), &compact), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> publication(
      compact, kirino_clock_publication_release);
  a.reset();
  s.bytes.clear();
  s.bytes.shrink_to_fit();
  for (auto owner : {static_cast<KirinoClockPublication *>(nullptr), compact}) {
    for (size_t index : {1u, 0u, 2u}) {
      auto p = project_point(si.get(), clock.get(), index, owner);
      const auto &v = *kirino_program_projection_view(p.get());
      if (v.state != KIRINO_PROJECTION_KNOWN)
        throw std::runtime_error("reordered program expected known, got state=" +
                                 std::to_string(v.state) + " reason=" + std::to_string(v.reason));
      CHECK(v.present);
      CHECK_EQ(v.present->association.state, KIRINO_SI_ASSOCIATION_BOUND);
      CHECK_EQ(v.present->association.service.source.value, v.service.source.value);
      CHECK_EQ(v.present->association.service.value, v.service.value);
      CHECK(v.following);
      CHECK_EQ(v.following->association.state, KIRINO_SI_ASSOCIATION_BOUND);
      CHECK_EQ(v.following->association.service.source.value, v.service.source.value);
      CHECK_EQ(v.following->association.service.value, v.service.value);
      CHECK_EQ(v.present->version, 0u);
    }
  }
}

static void future_revision_waits_for_its_pcr_receive_time() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  s.program(1, 'N');
  s.pes(913500);
  s.pcr(918000);
  s.pes(918000);
  s.pes(922500);
  s.pcr(927000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  for (size_t index = 0; index < 4; ++index) {
    auto p = project_point(si.get(), clock.get(), index);
    const auto &v = *kirino_program_projection_view(p.get());
    CHECK_EQ(v.state, KIRINO_PROJECTION_KNOWN);
    CHECK_EQ(v.present->version, index < 2 ? 0u : 1u);
  }
}

static void pending_program_activation_preserves_old_snapshots() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(918000);
  s.program();
  s.utc();
  feed(a.get(), s);
  auto before = snapshot(a.get());
  Stream tail;
  tail.cc = s.cc;
  tail.pcr(909000);
  tail.pcr(927000);
  feed(a.get(), tail, s.bytes.size());
  auto clock = snapshot_clock(a.get());
  auto current = snapshot(a.get());
  auto old = project_point(before.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(old.get())->state, KIRINO_PROJECTION_UNKNOWN);
  auto p = project_point(current.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_KNOWN);
  a.reset();
  current.reset();
  clock.reset();
  CHECK_EQ(kirino_program_projection_view(p.get())->present->version, 0u);
}

static void prior_interval_program_remains_a_service_baseline() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  s.pcr(1800000, 0, true);
  s.pes(1804500);
  s.utc();
  s.pcr(1809000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto p = project_point(si.get(), clock.get(), 1);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_KNOWN);
}

static void startup_activation_does_not_change_retained_si() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  feed(a.get(), s);
  auto before = snapshot(a.get());
  Stream tail;
  tail.cc = s.cc;
  tail.pcr(900000);
  tail.pes(904500);
  tail.utc();
  tail.pcr(909000);
  feed(a.get(), tail, s.bytes.size());
  auto clock = snapshot_clock(a.get());
  auto current = snapshot(a.get());
  auto old = project_point(before.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(old.get())->state, KIRINO_PROJECTION_UNKNOWN);
  auto p = project_point(current.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_KNOWN);
}

static void pending_program_does_not_activate_after_a_clock_break() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  feed(a.get(), s);
  a->ts()->clocks->discontinuity();
  Stream tail;
  tail.cc = s.cc;
  tail.pcr(900000);
  tail.pes(904500);
  tail.utc();
  tail.pcr(909000);
  feed(a.get(), tail, s.bytes.size());
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto p = project_point(si.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_UNKNOWN);
  Stream fresh;
  fresh.cc = tail.cc;
  fresh.program();
  fresh.pcr(918000);
  fresh.pes(922500);
  fresh.pcr(927000);
  feed(a.get(), fresh, uint64_t(s.bytes.size()) + tail.bytes.size());
  clock = snapshot_clock(a.get());
  si = snapshot(a.get());
  p = project_point(si.get(), clock.get(), 1);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_KNOWN);
}

static void empty_publication_waits_for_receive_time() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  for (uint8_t n : {0, 1})
    s.add(0x12, section(0x4e, 100, 1, n, 1, {0, 42, 0, 7, 1, 0x4e}));
  s.pes(913500);
  s.pcr(918000);
  s.pes(922500);
  s.pcr(927000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto before = project_point(si.get(), clock.get(), 1);
  CHECK_EQ(kirino_program_projection_view(before.get())->state, KIRINO_PROJECTION_KNOWN);
  auto after = project_point(si.get(), clock.get(), 2);
  CHECK_EQ(kirino_program_projection_view(after.get())->state, KIRINO_PROJECTION_ABSENT);
}

static void missing_replacement_history_remains_stale() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(922500);
  s.utc();
  s.pcr(909000);
  s.program(1, 'N');
  s.pcr(918000);
  s.pcr(927000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  CHECK_EQ(si->pf_history->publications.size(), 2u);
  auto lost = std::make_shared<kirino::timing::PFHistory>();
  lost->publications.push_back(si->pf_history->publications.front());
  si->pf_history = std::move(lost);
  auto p = project_point(si.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_STALE);
}

static void split_eit_uses_already_observed_right_pcr() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(913500);
  s.utc();
  s.add(0x12, eit());
  auto following = eit(1);
  following[19] = 0x30;
  following.resize(following.size() - 4);
  following.push_back(0xfe);
  following.push_back(180);
  following.resize(following.size() + 180, 0);
  following[25] = 191;
  const auto length = following.size() + 1;
  following[1] = uint8_t(0xb0 | (length >> 8));
  following[2] = uint8_t(length);
  checksum(following);
  auto first = packet(0x12, s.cc[0x12]++, true, std::span(following).first(183));
  s.bytes.insert(s.bytes.end(), first.begin(), first.end());
  s.pcr(909000);
  auto rest = packet(0x12, s.cc[0x12]++, false, std::span(following).subspan(183));
  s.bytes.insert(s.bytes.end(), rest.begin(), rest.end());
  s.pcr(918000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  CHECK_EQ(view(si).event_count, 2u);
  auto p = project_point(si.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_KNOWN);
}

static void native_field_uses_requested_source_time_for_activation() {
  using namespace kirino::timing;
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(882000);
  s.pes(891000);
  s.program();
  s.utc();
  s.pcr(909000);
  s.pcr(927000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto root = clock->evidence[0];
  auto packet = bind_packet_clock(root, {100, 1000, 7, true}, {400, 1000, 7, true}, 7);
  auto frame = bind_media_clock(packet, {100, 1000, 7, true}, {400, 1000, 7, true}, 7, 0, true);
  CHECK(frame);
  for (int start : {200, 400}) {
    auto field = bind_media_clock(frame, {start, 1000, 7, true}, {20, 1000, 7, true}, 7, 55);
    CHECK(field);
    KirinoProgramProjection *out = nullptr;
    CHECK_EQ(kirino_program_project(si.get(), clock.get(), root->point.service,
                                    evidence_stamp(field), &out),
             KIRINO_OK);
    Projection p(out, kirino_program_projection_release);
    CHECK_EQ(kirino_program_projection_view(p.get())->state,
             start == 200 ? KIRINO_PROJECTION_UNKNOWN : KIRINO_PROJECTION_KNOWN);
  }
}

static void activation_quota_refusal_preserves_owners_and_reacquires() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.program();
  feed(a.get(), s);
  auto held_si = snapshot(a.get());
  auto held_clock = snapshot_clock(a.get());
  const auto storage_limit = a->ts()->budget->max_storage;
  a->ts()->budget->max_storage = a->ts()->budget->usage().storage;
  Stream next;
  next.cc = s.cc;
  next.pcr(909000);
  feed(a.get(), next, s.bytes.size());
  a->ts()->budget->max_storage = storage_limit;
  auto lost = snapshot(a.get());
  CHECK(lost->pf_history->publications.empty());
  CHECK_EQ(lost->pf_history->evicted_services.size(), 1u);
  CHECK_EQ(held_si->pf_history->publications.size(), 1u);
  CHECK_EQ(view(held_si).events[0].event_id, 1000u);
  Stream recovery;
  recovery.cc = next.cc;
  recovery.pcr(918000);
  recovery.program();
  recovery.pcr(927000);
  recovery.pes(927000);
  recovery.utc();
  recovery.pcr(936000);
  feed(a.get(), recovery, uint64_t(s.bytes.size()) + next.bytes.size());
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto p = project_point(si.get(), clock.get(), 0);
  CHECK_EQ(kirino_program_projection_view(p.get())->state, KIRINO_PROJECTION_KNOWN);
}

static void observed_program_survives_future_eit_and_producer_destruction() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  auto prefix = s.bytes.size();
  s.program(1, 'N', 1);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto &c = *kirino_clock_snapshot_view(clock.get());
  CHECK_EQ(c.point_count, 1u);
  KirinoProgramProjection *out = nullptr;
  CHECK_EQ(
      kirino_program_project(si.get(), clock.get(), c.points[0].service, c.points[0].stamp, &out),
      KIRINO_OK);
  CHECK(out);
  auto &p = *kirino_program_projection_view(out);
  CHECK_EQ(p.state, KIRINO_PROJECTION_KNOWN);
  CHECK(p.present);
  CHECK_EQ(p.present->version, 0u);
  CHECK(p.program_observed_offset < prefix);
  CHECK_EQ(p.utc_lower.value, 950000);
  CHECK_EQ(p.utc_uncertainty.value, 1100000);
  CHECK_EQ(p.lower_utc_witness.value.ts.table_id, 0x73);
  CHECK(p.lower_utc_witness.value.ts.before_pcr_offset < p.lower_utc_witness.observed_offset);
  CHECK(p.lower_utc_witness.observed_offset < p.lower_utc_witness.value.ts.after_pcr_offset);
  a.reset();
  si.reset();
  clock.reset();
  CHECK_EQ(p.present->details.ts.short_events[0].name.raw[1], 'P');
  kirino_program_projection_release(out);
}

static void numeric_time_without_evidence_cannot_project() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto &c = *kirino_clock_snapshot_view(clock.get());
  auto stamp = c.points[0].stamp;
  stamp.evidence = nullptr;
  KirinoProgramProjection *out = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), clock.get(), c.points[0].service, stamp, &out),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->state, KIRINO_PROJECTION_UNKNOWN);
  kirino_program_projection_release(out);
  auto foreign = c.points[0].service;
  foreign.source.value++;
  stamp = c.points[0].stamp;
  CHECK_EQ(kirino_program_project(si.get(), clock.get(), foreign, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->state, KIRINO_PROJECTION_STALE);
  kirino_program_projection_release(out);
  stamp = c.points[0].stamp;
  stamp.presentation_epoch++;
  CHECK_EQ(kirino_program_project(si.get(), clock.get(), c.points[0].service, stamp, &out),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->state, KIRINO_PROJECTION_STALE);
  kirino_program_projection_release(out);
}

static void partial_empty_and_corrupt_are_different() {
  for (int mode : {0, 1, 2}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    if (mode == 1) {
      for (uint8_t n : {0, 1})
        s.add(0x12, section(0x4e, 100, 0, n, 1, {0, 42, 0, 7, 1, 0x4e}));
    } else
      s.program();
    s.pcr(900000);
    s.pes(904500);
    s.utc();
    s.pcr(909000);
    if (mode == 0)
      s.add(0x12, eit(0, 1));
    if (mode == 2) {
      auto corrupt = eit();
      corrupt.back() ^= 1;
      s.add(0x12, corrupt);
    }
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    auto si = snapshot(a.get());
    auto &v = *kirino_clock_snapshot_view(c.get());
    KirinoProgramProjection *p = nullptr;
    CHECK_EQ(kirino_program_project(si.get(), c.get(), v.points[0].service, v.points[0].stamp, &p),
             KIRINO_OK);
    auto &value = *kirino_program_projection_view(p);
    CHECK_EQ(value.state, mode == 1 ? KIRINO_PROJECTION_ABSENT : KIRINO_PROJECTION_KNOWN);
    if (mode != 1)
      CHECK_EQ(value.acquisition.state, KIRINO_ACQUISITION_PARTIAL);
    kirino_program_projection_release(p);
  }
}

static void other_ts_and_conflicting_unknown_onid_do_not_become_present() {
  for (bool unknown : {false, true}) {
    auto a = analysis_clock();
    Stream s;
    if (unknown) {
      s.add(0, pat());
      s.add(0x100, pmt());
      s.program();
    } else
      s.headers();
    for (uint8_t n : {0, 1}) {
      auto e = eit(n);
      e[19] = n ? 0x30 : 0;
      if (unknown)
        e[11] = 99;
      else
        e[0] = 0x4f;
      e.resize(e.size() - 4);
      checksum(e);
      s.add(0x12, e);
    }
    s.pcr(900000);
    s.pes(904500);
    s.utc();
    s.pcr(909000);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    auto si = snapshot(a.get());
    auto &v = *kirino_clock_snapshot_view(c.get());
    KirinoProgramProjection *p = nullptr;
    CHECK_EQ(kirino_program_project(si.get(), c.get(), v.points[0].service, v.points[0].stamp, &p),
             KIRINO_OK);
    CHECK_EQ(kirino_program_projection_view(p)->state,
             unknown ? KIRINO_PROJECTION_AMBIGUOUS : KIRINO_PROJECTION_UNKNOWN);
    kirino_program_projection_release(p);
  }
}

static void seek_requires_new_clock_evidence() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto old = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto &v = *kirino_clock_snapshot_view(old.get());
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 500000, nullptr), KIRINO_OK);
  auto next = snapshot_clock(a.get());
  KirinoProgramProjection *p = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), next.get(), v.points[0].service, v.points[0].stamp, &p),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(p)->state, KIRINO_PROJECTION_STALE);
  kirino_program_projection_release(p);
}

static void readded_service_requires_fresh_pf_observation() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  Stream next;
  next.cc = s.cc;
  next.add(0, section(0, 42, 1, 0, 0, {}));
  next.add(0, pat(2));
  auto pm = pmt();
  pm[5] = 0xc3;
  pm.resize(pm.size() - 4);
  checksum(pm);
  next.add(0x100, pm);
  next.pcr(900000);
  next.pes(904500);
  next.utc();
  next.pcr(909000);
  feed(a.get(), next, s.bytes.size());
  auto c = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(v.point_count, 2u);
  CHECK(v.points[0].service.value != v.points[1].service.value);
  KirinoProgramProjection *p = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), c.get(), v.points[1].service, v.points[1].stamp, &p),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(p)->state, KIRINO_PROJECTION_UNKNOWN);
  kirino_program_projection_release(p);
  Stream fresh;
  fresh.cc = next.cc;
  fresh.program();
  fresh.pes(918000);
  fresh.pcr(918000);
  feed(a.get(), fresh, uint64_t(s.bytes.size()) + next.bytes.size());
  c = snapshot_clock(a.get());
  si = snapshot(a.get());
  auto &current = *kirino_clock_snapshot_view(c.get());
  auto &point = current.points[current.point_count - 1];
  CHECK_EQ(kirino_program_project(si.get(), c.get(), point.service, point.stamp, &p), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(p)->state, KIRINO_PROJECTION_KNOWN);
  kirino_program_projection_release(p);
}

static void owned_native_extent_and_presentation_epochs() {
  using namespace kirino::timing;
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto root = clock->evidence[0];
  auto service = root->point.service;
  auto packet = bind_packet_clock(root, {100, 1000, 7, true}, {40, 1000, 7, true}, 7);
  CHECK(packet);
  auto frame = bind_media_clock(packet, {100, 1000, 7, true}, {40, 1000, 7, true}, 7, 0, true);
  CHECK(frame);
  auto field = bind_media_clock(frame, {120, 1000, 7, true}, {20, 1000, 7, true}, 7, 55);
  CHECK(field);
  auto stamp = evidence_stamp(field);
  KirinoProgramProjection *out = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), clock.get(), service, stamp, &out), KIRINO_OK);
  auto &p = *kirino_program_projection_view(out);
  CHECK_EQ(p.state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(p.utc_lower.value, 970000);
  CHECK_EQ(p.native_epoch, 7u);
  CHECK_EQ(p.presentation_epoch, 55u);
  CHECK_EQ(p.valid_begin.epoch, 7u);
  kirino_program_projection_release(out);
  CHECK(!bind_media_clock(frame, {120, 1000, 8, true}, {20, 1000, 8, true}, 8, 55));
  CHECK(!bind_media_clock(frame, {130, 1000, 7, true}, {20, 1000, 7, true}, 7, 55));
  stamp.time.value = 140000;
  CHECK_EQ(kirino_program_project(si.get(), clock.get(), service, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->reason, KIRINO_PROJECTION_NO_EVIDENCE);
  kirino_program_projection_release(out);
  stamp = evidence_stamp(field);
  ++stamp.presentation_epoch;
  CHECK_EQ(kirino_program_project(si.get(), clock.get(), service, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->state, KIRINO_PROJECTION_STALE);
  kirino_program_projection_release(out);
}

static void film_clock_requires_contiguous_inputs() {
  using namespace kirino::timing;
  auto analysis = analysis_clock();
  Stream stream;
  stream.headers();
  stream.pcr(900000);
  stream.pes(904500);
  stream.pes(907503);
  stream.pcr(909000);
  feed(analysis.get(), stream);
  auto clock = snapshot_clock(analysis.get());
  CHECK_EQ(clock->evidence.size(), 2u);
  const KirinoTime first{0, 90000, 7, true}, step{3003, 90000, 7, true};
  auto left = bind_packet_clock(clock->evidence[0], first, step, 7);
  auto right = bind_packet_clock(clock->evidence[1], step, step, 7);
  const KirinoTime film{1001, 24000, 7, true};
  CHECK(!bind_media_clock(left, first, film, 7));
  auto proof = bind_film_clock(left, right, false, first, film);
  CHECK(proof);
  CHECK_EQ(proof->origin, clock->evidence[0]);
  CHECK(bind_media_clock(proof, first, film, 7, 42));
  CHECK(!bind_film_clock(left, nullptr, false, first, film));
  CHECK(!bind_film_clock(right, left, false, first, film));
  CHECK(!bind_film_clock(left, right, false, first, {1, 10, 7, true}));
  CHECK(!bind_film_clock(left, right, false, first, {1001, 24000, 8, true}));
  auto partial = bind_media_clock(left, first, {30, 1000, 7, true}, 7);
  CHECK(!bind_film_clock(partial, right, false, first, film));
}

static void continuous_pts_history_preserves_recent_program_evidence() {
  KirinoAnalysisConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.observe_clock = true;
  config.max_parsed_bytes = 256 * 1024;
  auto a = analysis(&config);
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.utc();
  s.pcr(909000);
  const auto first_offset = s.bytes.size();
  s.pes(909000);
  feed(a.get(), s);
  auto first = a->ts()->clocks->packet_evidence(first_offset, 0x101, 909000);
  CHECK(first);
  const auto next_offset = s.bytes.size();
  s.bytes.clear();
  uint64_t last_offset = 0;
  uint64_t pts = 909000;
  for (int i = 0; i < 600; ++i) {
    pts += 1500;
    s.pcr(pts);
    last_offset = uint64_t(next_offset) + s.bytes.size();
    s.pes(pts);
  }
  s.pcr(pts + 1500);
  feed(a.get(), s, next_offset);
  auto evidence = a->ts()->clocks->packet_evidence(last_offset, 0x101, pts);
  CHECK(evidence);
  auto si = snapshot(a.get());
  KirinoClockPublication *compact = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(a.get(), &compact), KIRINO_OK);
  KirinoProgramProjection *raw = nullptr;
  CHECK_EQ(kirino_program_project_publication(si.get(), compact, evidence->point.service,
                                              evidence->point.stamp, &raw),
           KIRINO_OK);
  Projection result(raw, kirino_program_projection_release);
  const auto &view = *kirino_program_projection_view(result.get());
  CHECK_EQ(view.state, KIRINO_PROJECTION_KNOWN);
  CHECK(view.present);
  raw = nullptr;
  CHECK_EQ(kirino_program_project_publication(si.get(), compact, first->point.service,
                                              first->point.stamp, &raw),
           KIRINO_OK);
  result.reset(raw);
  CHECK_EQ(kirino_program_projection_view(result.get())->reason, KIRINO_PROJECTION_EVICTED);
  kirino_clock_publication_release(compact);
}

static void compact_publication_is_exact_and_owned() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto full = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  const auto point = kirino_clock_snapshot_view(full.get())->points[0];
  auto owner = full->evidence[0];
  KirinoClockPublication *compact = nullptr, *again = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(a.get(), &compact), KIRINO_OK);
  CHECK_EQ(kirino_analysis_clock_publication(a.get(), &again), KIRINO_OK);
  CHECK(compact == again);
  kirino_clock_publication_release(again);
  KirinoProgramProjection *left = nullptr, *right = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), full.get(), point.service, point.stamp, &left),
           KIRINO_OK);
  CHECK_EQ(
      kirino_program_project_publication(si.get(), compact, point.service, point.stamp, &right),
      KIRINO_OK);
  auto l = *kirino_program_projection_view(left), r = *kirino_program_projection_view(right);
  CHECK_EQ(l.state, r.state);
  CHECK_EQ(l.reason, r.reason);
  CHECK_EQ(l.utc_lower.value, r.utc_lower.value);
  CHECK_EQ(l.present->event_id, r.present->event_id);
  kirino_program_projection_release(left);
  kirino_program_projection_release(right);
  a->ts()->clocks->pressure();
  CHECK_EQ(kirino_analysis_clock_publication(a.get(), &again), KIRINO_OK);
  CHECK_EQ(kirino_program_project_publication(si.get(), again, point.service, point.stamp, &right),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(right)->reason, KIRINO_PROJECTION_EVICTED);
  kirino_program_projection_release(right);
  kirino_clock_publication_release(again);
  a.reset();
  full.reset();
  CHECK_EQ(
      kirino_program_project_publication(si.get(), compact, point.service, point.stamp, &right),
      KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(right)->state, KIRINO_PROJECTION_KNOWN);
  kirino_program_projection_release(right);
  kirino_clock_publication_release(compact);
}

static void compact_rejects_fifo_interval_eviction_and_foreign_journal() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto full = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto proof = full->evidence[0];
  const auto stamp = full->view.points[0].stamp;
  const auto service = proof->point.service;
#ifdef KIRINO_SI_TEST_WORK
  const auto before = kirino::analysis::work_counts.clock_snapshot;
#endif
  for (uint64_t n = 0; n < 4200; ++n) {
    Stream next;
    next.cc = s.cc;
    next.pcr(909001 + n);
    next.pes(904501 + n);
    CHECK_EQ(kirino_analysis_feed(a.get(), next.bytes.data(), next.bytes.size(), s.bytes.size()),
             KIRINO_OK);
    s.bytes.resize(s.bytes.size() + next.bytes.size());
    s.cc = next.cc;
    KirinoClockPublication *p = nullptr;
    CHECK_EQ(kirino_analysis_clock_publication(a.get(), &p), KIRINO_OK);
    kirino_clock_publication_release(p);
  }
#ifdef KIRINO_SI_TEST_WORK
  CHECK_EQ(kirino::analysis::work_counts.clock_snapshot, before);
#endif
  KirinoClockPublication *p = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(a.get(), &p), KIRINO_OK);
  KirinoProgramProjection *out = nullptr;
  CHECK_EQ(kirino_program_project_publication(si.get(), p, service, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->reason, KIRINO_PROJECTION_EVICTED);
  kirino_program_projection_release(out);
  kirino_clock_publication_release(p);
  auto b = analysis_clock();
  Stream foreign;
  foreign.headers();
  foreign.program();
  foreign.pcr(900000);
  foreign.pes(904500);
  foreign.utc();
  foreign.pcr(909000);
  feed(b.get(), foreign);
  CHECK_EQ(kirino_analysis_clock_publication(b.get(), &p), KIRINO_OK);
  // Deliberately equal public numeric observation fields still cannot mint the
  // private journal identity of a canonical root from another producer.
  p->observation = proof->point.observation;
  CHECK_EQ(kirino_program_project_publication(si.get(), p, service, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(out)->reason, KIRINO_PROJECTION_EVICTED);
  kirino_program_projection_release(out);
  kirino_clock_publication_release(p);
}

static void l_eit_preference_activates_at_receive_time() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.program();
  s.utc();
  s.pcr(909000);
  s.pes(913500);
  s.pcr(918000);
  s.program(0, 'L', 0, 0x27, 3);
  s.pcr(927000);
  s.pes(931500);
  s.program(1, 'H');
  s.pcr(936000);
  s.pes(940500);
  s.add(0x27, eit_l(1, 1));
  s.pcr(945000);
  s.pes(949500);
  s.pcr(954000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  CHECK_EQ(kirino_clock_snapshot_view(clock.get())->point_count, 4u);
  for (size_t n = 0; n < 4; ++n) {
    auto result = project_point(si.get(), clock.get(), n);
    auto &v = *kirino_program_projection_view(result.get());
    CHECK_EQ(v.state, KIRINO_PROJECTION_KNOWN);
    CHECK(v.program_source.kind == KIRINO_TRANSPORT_TS);
    CHECK_EQ(v.program_source.value.ts.pid, n == 0 ? 0x12 : 0x27);
    CHECK(v.present);
    CHECK_EQ(v.present->source.value.ts.pid, v.program_source.value.ts.pid);
    CHECK_EQ(v.present->version, 0u);
    if (n > 0)
      CHECK_EQ(v.acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  }
}

static void l_eit_eviction_does_not_fall_back_to_h() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.program();
  s.utc();
  s.pcr(909000);
  s.program(0, 'L', 0, 0x27, 3);
  s.pcr(918000);
  uint64_t time = 918000;
  for (unsigned n = 1; n <= 260; ++n) {
    s.program(n % 32, 'H');
    time += 9000;
    s.pcr(time);
  }
  s.pes(time + 4500);
  s.pcr(time + 9000);
  feed(a.get(), s);
  auto clock = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  auto result = project_point(si.get(), clock.get(), 0);
  auto &v = *kirino_program_projection_view(result.get());
  CHECK_EQ(v.state, KIRINO_PROJECTION_STALE);
  CHECK_EQ(v.reason, KIRINO_PROJECTION_EVICTED);
}

static void l_eit_without_sdt_and_empty_service() {
  for (bool include_h : {false, true})
    for (bool empty : {false, true}) {
      auto a = analysis_clock();
      Stream s;
      s.add(0, pat());
      s.add(0x100, pmt());
      s.pcr(900000);
      if (include_h)
        s.program();
      s.utc();
      s.pcr(909000);
      if (empty) {
        for (uint8_t n : {0, 1})
          s.add(0x27, section(0x4e, 100, 0, n, 3, {0, 42, 0, 7, 3, 0x4e}));
      } else
        s.program(0, 'L', 0, 0x27, 3);
      s.pcr(918000);
      s.pes(922500);
      s.pcr(927000);
      feed(a.get(), s);
      auto clock = snapshot_clock(a.get());
      auto si = snapshot(a.get());
      auto result = project_point(si.get(), clock.get(), 0);
      auto &v = *kirino_program_projection_view(result.get());
      CHECK_EQ(v.state, empty ? KIRINO_PROJECTION_ABSENT : KIRINO_PROJECTION_KNOWN);
      CHECK(v.program_source.kind == KIRINO_TRANSPORT_TS);
      CHECK_EQ(v.program_source.value.ts.pid, 0x27);
    }
}

int main() {
  try {
    l_eit_without_sdt_and_empty_service();
    l_eit_preference_activates_at_receive_time();
    l_eit_eviction_does_not_fall_back_to_h();
    reordered_pes_use_presentation_time_for_program_applicability();
    future_revision_waits_for_its_pcr_receive_time();
    pending_program_activation_preserves_old_snapshots();
    prior_interval_program_remains_a_service_baseline();
    startup_activation_does_not_change_retained_si();
    pending_program_does_not_activate_after_a_clock_break();
    empty_publication_waits_for_receive_time();
    missing_replacement_history_remains_stale();
    split_eit_uses_already_observed_right_pcr();
    native_field_uses_requested_source_time_for_activation();
    activation_quota_refusal_preserves_owners_and_reacquires();
    continuous_pts_history_preserves_recent_program_evidence();
    compact_publication_is_exact_and_owned();
    compact_rejects_fifo_interval_eviction_and_foreign_journal();
    observed_program_survives_future_eit_and_producer_destruction();
    numeric_time_without_evidence_cannot_project();
    partial_empty_and_corrupt_are_different();
    other_ts_and_conflicting_unknown_onid_do_not_become_present();
    seek_requires_new_clock_evidence();
    readded_service_requires_fresh_pf_observation();
    owned_native_extent_and_presentation_epochs();
    film_clock_requires_contiguous_inputs();
    std::cout << "program_projection: 22/22 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
