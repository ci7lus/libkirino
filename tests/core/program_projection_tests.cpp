// SPDX-License-Identifier: MPL-2.0
#include "clock_fixture.hpp"
#include "timing/clock_map.hpp"
#include <iostream>
using namespace clock_test;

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
  CHECK_EQ(p.lower_utc_witness.table_id, 0x73);
  CHECK(p.lower_utc_witness.before_pcr_offset < p.lower_utc_witness.observed_offset);
  CHECK(p.lower_utc_witness.observed_offset < p.lower_utc_witness.after_pcr_offset);
  a.reset();
  si.reset();
  clock.reset();
  CHECK_EQ(p.present->short_events[0].name.raw[1], 'P');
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
  fresh.pes(907000);
  fresh.pcr(918000);
  feed(a.get(), fresh, s.bytes.size() + next.bytes.size());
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

int main() {
  try {
    observed_program_survives_future_eit_and_producer_destruction();
    numeric_time_without_evidence_cannot_project();
    partial_empty_and_corrupt_are_different();
    other_ts_and_conflicting_unknown_onid_do_not_become_present();
    seek_requires_new_clock_evidence();
    readded_service_requires_fresh_pf_observation();
    owned_native_extent_and_presentation_epochs();
    std::cout << "program_projection: 7/7 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
