// SPDX-License-Identifier: MPL-2.0
#include "dvr/archive.hpp"
#include "dvr/transport_index.hpp"
#include "dvr_writer_fixture.hpp"
#include <iostream>
using namespace dvr_test;

KirinoDVR *make_dvr(uint64_t packets = 128, uint64_t future_packets = 0,
                    uint64_t bootstrap_bytes = 65536) {
  KirinoDVRLimits l{};
  l.max_total_bytes = 4 * 1024 * 1024;
  l.max_past_bytes = packets * 188;
  l.max_future_bytes = future_packets * 188;
  l.max_index_bytes = 1024 * 1024;
  l.max_index_entries = 128;
  l.max_bootstrap_bytes = bootstrap_bytes;
  l.max_snapshot_bytes = 65536;
  l.max_readers = 4;
  l.max_reader_bytes = 65536;
  l.max_jobs = 4;
  l.max_export_pin_bytes = 65536;
  l.max_writer_queue_bytes = 65536;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  return d;
}

using Snapshot = std::unique_ptr<KirinoDVRSnapshot, decltype(&kirino_dvr_snapshot_release)>;

Snapshot snapshot(KirinoDVR *d) {
  KirinoDVRSnapshot *s = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(d, &s, nullptr), KIRINO_OK);
  return {s, kirino_dvr_snapshot_release};
}

void feed(KirinoDVR *d, const Stream &s, size_t &offset) {
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data() + offset, s.bytes.size() - offset, offset, nullptr),
           KIRINO_OK);
  offset = s.bytes.size();
}

void test_repeated_complete_tables_replace_evicted_bootstrap_occurrence() {
  auto d = make_dvr(12);
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  auto first = snapshot(d);
  CHECK_GT(kirino_dvr_snapshot_view(first.get())->range_count, 0u);
  for (uint64_t n = 0; n < 5; ++n) {
    s.headers();
    s.pcr(180000 + n * 90000);
    s.pes(180000 + n * 90000, mpeg2());
    feed(d, s, used);
  }
  auto current = snapshot(d);
  auto view = kirino_dvr_snapshot_view(current.get());
  CHECK_GT(view->retained_begin, 0u);
  CHECK_GT(view->range_count, 0u);
  CHECK_LE(d->ts_index()->points().back().bootstrap->begin,
           d->ts_index()->points().back().pes_offset);
  CHECK(d->ts_index()->points().back().bootstrap->begin >= view->retained_begin);
  CHECK_GT(kirino_dvr_snapshot_view(first.get())->range_count, 0u);
  kirino_dvr_release(d);
}

void test_repeated_pid_cannot_turn_first_unsupported_stream_into_aac() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  s.add(0x100, si_test::section(2, 100, 0, 0, 1,
                                {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x24, 0xe1, 2, 0xf0, 0}));
  s.add(0x100, si_test::section(2, 100, 0, 1, 1, {0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  s.pcr(90000);
  s.pes(90000, stereo_adts(), 0x102);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 1u);
  CHECK_EQ(d->ts_index()->points().front().pid, 0x101);
  kirino_dvr_release(d);
}

Stream duplicate_pcr_stream() {
  Stream s;
  s.headers();
  auto first = s.pes(90000, mpeg2());
  CHECK(s.bytes[first + 4] >= 7);
  s.bytes[first + 5] |= 0x10;
  clock_test::Stream clocks;
  clocks.pcr(90000);
  clocks.pcr(90001, 1);
  std::copy_n(clocks.bytes.begin() + 6, 6, s.bytes.begin() + first + 6);
  Bytes duplicate(s.bytes.begin() + first, s.bytes.end());
  std::copy_n(clocks.bytes.begin() + 188 + 6, 6, duplicate.begin() + 6);
  s.bytes.insert(s.bytes.end(), duplicate.begin(), duplicate.end());
  return s;
}

void test_duplicate_with_updated_pcr_preserves_timeline() {
  auto d = make_dvr();
  auto s = duplicate_pcr_stream();
  s.pes(180000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  const auto &points = d->ts_index()->points();
  CHECK_EQ(points.size(), 2u);
  CHECK_EQ(points.front().epoch, points.back().epoch);
  CHECK(points.back().bootstrap);
  CHECK_EQ(points.back().bootstrap->raw_pcr, 90001u);
  auto current = snapshot(d);
  CHECK_EQ(kirino_dvr_snapshot_view(current.get())->range_count, 1u);
  CHECK_EQ(d->ts_index()->boundary_end(d->ts_index()->position(points.front()).service,
                                       points.front().epoch, s.bytes.size()),
           s.bytes.size());
  kirino_dvr_release(d);
}

void test_duplicate_with_non_pcr_changes_still_ends_timeline() {
  for (auto byte : {5u, 12u, 187u}) {
    auto d = make_dvr();
    auto s = duplicate_pcr_stream();
    auto duplicate = s.bytes.size() - 188;
    s.bytes[duplicate + byte] ^= 0x20;
    s.pcr(180000);
    s.pes(180000, mpeg2());
    size_t used = 0;
    feed(d, s, used);
    const auto &points = d->ts_index()->points();
    CHECK(points.size() >= 2);
    CHECK(points.front().epoch != points.back().epoch);
    CHECK_EQ(d->ts_index()->boundary_end(d->ts_index()->position(points.front()).service,
                                         points.front().epoch, s.bytes.size()),
             duplicate);
    kirino_dvr_release(d);
  }
}

void test_wrap_reordered_pts_and_discontinuity_ranges() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr((1ULL << 33) - 90000);
  s.pes((1ULL << 33) - 90000, mpeg2());
  s.pes(90000, mpeg2());
  s.pes(45000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  const auto &points = d->ts_index()->points();
  CHECK_EQ(points.size(), 3u);
  CHECK_EQ(d->ts_index()->position(points[0]).timeline_epoch,
           d->ts_index()->position(points[1]).timeline_epoch);
  CHECK_GT(d->ts_index()->position(points[1]).ts.pts90k,
           d->ts_index()->position(points[0]).ts.pts90k);
  CHECK(d->ts_index()->position(points[2]).ts.pts90k <
        d->ts_index()->position(points[1]).ts.pts90k);
  auto v = snapshot(d);
  KirinoDVRPosition pos{};
  CHECK_EQ(kirino_dvr_position(v.get(), 0, {90000, 90000, 0, true}, &pos, nullptr),
           KIRINO_INVALID_DATA);
  kirino_dvr_release(d);
}

void test_unproven_final_pes_is_not_a_seek_point() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2(), 0x101, true);
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 0u);
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  CHECK_EQ(d->ts_index()->points().size(), 0u);
  kirino_dvr_release(d);
}

void test_open_gop_preroll_does_not_present_unresolved_leading_b_frames() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2(false));
  size_t used = 0;
  feed(d, s, used);
  auto v = snapshot(d);
  CHECK_GT(kirino_dvr_snapshot_view(v.get())->range_count, 0u);
  CHECK(d->ts_index()->position(d->ts_index()->points().front()).ts.pts90k >= 90000);
  kirino_dvr_release(d);
}

void test_mpeg2_h264_aac_bootstrap_uses_original_packets() {
  for (auto type : {uint8_t(0x02), uint8_t(0x1b), uint8_t(0x0f)}) {
    auto d = make_dvr();
    Stream s;
    s.headers(0, type);
    s.pcr(90000);
    Bytes payload = type == 0x02   ? mpeg2()
                    : type == 0x1b ? Bytes{0, 0, 1,    0x67, 66, 0, 30, 0x80, 0,
                                           0, 1, 0x68, 0xc0, 0,  0, 1,  0x65, 0xb8}
                                   : Bytes{0xff, 0xf1, 0x4c, 0x80, 0x01, 0x1f, 0xfc, 0xe0};
    auto at = s.pes(90000, payload);
    size_t used = 0;
    feed(d, s, used);
    CHECK_EQ(d->ts_index()->points().size(), 1u);
    CHECK(d->ts_index()->points().front().random_access());
    CHECK_EQ(d->ts_index()->points().front().pes_offset, at);
    CHECK_EQ(d->ts_index()->points().front().bootstrap->begin, 0u);
    Bytes retained(s.bytes.size());
    CHECK_EQ(d->store->copy(0, retained), retained.size());
    CHECK_EQ(retained, s.bytes);
    kirino_dvr_release(d);
  }
}

void test_pts_prefix_tolerance_preserves_dvr_ranges_and_original_positions() {
  for (unsigned prefix : {1u, 2u, 3u}) {
    for (int bad_marker : {-1, 0, 2, 4}) {
      auto d = make_dvr();
      Stream s;
      s.headers();
      s.pcr(90000);
      const auto at = s.pes(90000, mpeg2());
      const auto payload = at + 5 + s.bytes[at + 4];
      s.bytes[payload + 9] = uint8_t((s.bytes[payload + 9] & 15) | (prefix << 4));
      if (bad_marker >= 0)
        s.bytes[payload + 9 + bad_marker] &= 0xfe;
      s.pcr(180000);
      size_t used = 0;
      feed(d, s, used);
      CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
      auto snap = snapshot(d);
      const auto *v = kirino_dvr_snapshot_view(snap.get());
      CHECK_EQ(v->range_count, bad_marker < 0 ? 1u : 0u);
      if (bad_marker < 0) {
        CHECK_EQ(d->ts_index()->position(d->ts_index()->points().front()).ts.pts90k, 90000);
        CHECK_EQ(d->ts_index()->points().front().pes_offset, at);
        CHECK_EQ(d->ts_index()->points().front().bootstrap->begin, 0u);
      }
      kirino_dvr_release(d);
    }
  }
}

void test_non_rap_complete_pes_extends_playable_range() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.pes(180000, Bytes{0, 0, 1, 0, 0, 0x17, 0xff, 0xf8});
  size_t used = 0;
  feed(d, s, used);
  auto snap = snapshot(d);
  const auto *v = kirino_dvr_snapshot_view(snap.get());
  CHECK_EQ(v->range_count, 1u);
  CHECK_GT(v->ranges[0].end.ts.pts90k, 180000);
  CHECK_EQ(d->ts_index()->points().size(), 2u);
  CHECK(!d->ts_index()->points().back().random_access());
  kirino_dvr_release(d);
}

void test_cc_gap_and_scrambled_pes_do_not_join_old_clock() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.cc[0x101] += 2;
  s.pes(180000, mpeg2());
  s.pcr(270000);
  auto invalid = s.pes(270000, mpeg2());
  s.bytes[invalid + 3] |= 0x80;
  s.headers();
  s.pcr(360000);
  s.pes(360000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 2u);
  CHECK(d->ts_index()->position(d->ts_index()->points()[0]).timeline_epoch !=
        d->ts_index()->position(d->ts_index()->points()[1]).timeline_epoch);
  kirino_dvr_release(d);
}

void test_pce_original_packet_is_part_of_later_audio_bootstrap() {
  auto d = make_dvr();
  Stream s;
  s.headers(0, 0x0f);
  s.pcr(90000);
  auto pce_at = s.pes(90000, pce_adts());
  s.pes(180000, Bytes{0xff, 0xf1, 0x4c, 0, 0x01, 0x1f, 0xfc, 0xe0});
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 2u);
  CHECK_LE(d->ts_index()->points().back().bootstrap->begin, pce_at);
  kirino_dvr_release(d);
}

void test_same_version_table_reuses_parsed_owner_and_reports_new_offsets() {
  auto a = si_test::analysis();
  std::vector<const kirino::analysis::SectionData *> owners;
  std::vector<uint64_t> offsets;
  a->ts()->program_table_receipt = [&](const auto &key, const auto &table, auto n, auto begin,
                                       auto end) {
    if (key.id != 0)
      return;
    CHECK_GT(end, begin);
    owners.push_back(table.published.at(n).data.get());
    offsets.push_back(begin);
  };
  Stream s;
  s.headers();
  s.headers();
  CHECK_EQ(kirino_analysis_feed(a.get(), s.bytes.data(), s.bytes.size(), 0), KIRINO_OK);
  CHECK_EQ(kirino_analysis_finish(a.get()), KIRINO_OK);
  CHECK_EQ(owners.size(), 2u);
  CHECK_EQ(owners[0], owners[1]);
  CHECK_GT(offsets[1], offsets[0]);
}

void test_bad_crc_and_split_pes_never_invent_bootstrap() {
  auto d = make_dvr();
  Stream s;
  auto pat = si_test::pat();
  pat.back() ^= 1;
  s.add(0, pat);
  s.add(0x100, si_test::pmt());
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 0u);
  s.headers();
  s.pcr(180000);
  auto data = mpeg2();
  data.insert(data.end(), 500, 0x55);
  s.pes(180000, data);
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 1u);
  kirino_dvr_release(d);
}

void test_snapshot_distinguishes_reserved_index_from_resident_bytes() {
  auto d = make_dvr();
  auto s = snapshot(d);
  auto v = kirino_dvr_snapshot_view(s.get());
  CHECK(v->used_bytes < v->reserved_bytes);
  CHECK_LE(v->reserved_bytes, 4u * 1024 * 1024);
  kirino_dvr_release(d);
}

void test_multisection_pat_waits_for_complete_matching_version() {
  auto d = make_dvr();
  Stream s;
  auto first = si_test::section(0, 42, 0, 0, 1, {0, 100, 0xe1, 0});
  auto last = si_test::section(0, 42, 0, 1, 1, {});
  s.add(0, first);
  s.add(0x100, si_test::pmt());
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 0u);
  s.add(0, last);
  auto table = si_test::pmt();
  table[12] = 2;
  table.resize(table.size() - 4);
  si_test::checksum(table);
  s.add(0x100, table);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 1u);
  kirino_dvr_release(d);
}

void test_disabled_dvr_builds_no_history_index() {
  auto d = make_dvr();
  auto limits = d->limits;
  kirino_dvr_release(d);
  limits.max_past_bytes = 0;
  limits.max_future_bytes = 188 * 10;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  CHECK(d->index == nullptr);
  auto snap = snapshot(d);
  CHECK_EQ(kirino_dvr_snapshot_view(snap.get())->reason, KIRINO_DVR_DISABLED);
  CHECK_EQ(kirino_dvr_snapshot_view(snap.get())->range_count, 0u);
  kirino_dvr_release(d);
}

void test_split_pmt_occurrence_includes_all_original_packets() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  Bytes body{0xe1, 1, 0xf0, 200, 0x80, 198};
  body.insert(body.end(), 198, 0x55);
  Bytes stream{2, 0xe1, 1, 0xf0, 0};
  body.insert(body.end(), stream.begin(), stream.end());
  s.add(0x100, si_test::section(2, 100, 0, 0, 0, body));
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 1u);
  CHECK_EQ(d->ts_index()->points().front().bootstrap->begin, 0u);
  CHECK_EQ(d->ts_index()->points().front().pes_offset, 4u * 188);
  kirino_dvr_release(d);
}

void test_retained_snapshot_quota_recovers_after_release() {
  auto d = make_dvr();
  std::vector<Snapshot> held;
  bool limited = false;
  for (unsigned n = 0; n < 1000; ++n) {
    KirinoDVRSnapshot *out = nullptr;
    auto status = kirino_dvr_snapshot(d, &out, nullptr);
    if (status == KIRINO_LIMIT) {
      CHECK_EQ(out, nullptr);
      limited = true;
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    held.emplace_back(out, kirino_dvr_snapshot_release);
  }
  CHECK(limited);
  held.clear();
  auto next = snapshot(d);
  CHECK(next != nullptr);
  kirino_dvr_release(d);
}

void test_audio_rap_cannot_replace_video_bootstrap() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  s.add(0x100, si_test::section(2, 100, 0, 0, 0,
                                {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  s.pcr(90000);
  auto video = s.pes(90000, mpeg2());
  s.pcr(180000);
  s.pes(180000, pce_adts(), 0x102);
  size_t fed = 0;
  feed(d, s, fed);
  CHECK_GT(d->ts_index()->points().size(), 1u);
  auto requested = d->ts_index()->position(d->ts_index()->points().back());
  auto point = d->ts_index()->access_point(requested, d->read_begin(), d->read_end());
  CHECK(point);
  CHECK_EQ(point->pes_offset, video);
  CHECK_EQ(point->pid, 0x101);
  kirino_dvr_release(d);
}

void test_selected_edge_requires_both_completed_tracks() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  s.add(0x100, si_test::section(2, 100, 0, 0, 0,
                                {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.pcr(120000);
  s.pes(120000, pce_adts(), 0x102);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  KirinoDVRPlaybackSelection selection{d->ts_index()->position(d->ts_index()->points().back()),
                                       true, true, 0x101, 0x102};
  KirinoDVREdgeResult result{};
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &result, nullptr), KIRINO_OK);
  CHECK_EQ(result.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(result.edge.ts.pts90k, 120000);
  selection.has_audio = false;
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &result, nullptr), KIRINO_OK);
  CHECK_EQ(result.edge.ts.pts90k, 180000);
  selection.has_audio = true;
  selection.has_video = false;
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &result, nullptr), KIRINO_OK);
  CHECK_EQ(result.edge.ts.pts90k, 120000);
  selection.has_audio = false;
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &result, nullptr), KIRINO_OK);
  CHECK_EQ(result.reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  ++selection.scope.source.value;
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &result, nullptr), KIRINO_OK);
  CHECK_EQ(result.reason, KIRINO_DVR_STALE_IDENTITY);
  kirino_dvr_release(d);
}

void test_future_limit_and_catch_up_completion_are_serialized() {
  for (bool seal_first : {false, true}) {
    auto d = make_dvr(128, 4);
    Stream s;
    for (uint64_t n = 0; n < 4; ++n) {
      s.headers();
      s.pcr(90000 + n * 9000);
      s.pes(90000 + n * 9000, mpeg2());
    }
    size_t used = 0;
    feed(d, s, used);
    auto position = d->ts_index()->position(d->ts_index()->points().back());
    KirinoDVRWindowResult window{};
    CHECK_EQ(dvr_test::enter_window(d, &position, &window, nullptr), KIRINO_OK);
    CHECK_EQ(window.state, KIRINO_DVR_ACTIVE);
    KirinoDVRPlaybackSelection selection{position, true, false, 0x101, 0};
    KirinoDVREdgeResult edge{};
    auto receive = [&] {
      for (uint64_t n = 4; n < 8; ++n) {
        s.headers();
        s.pcr(90000 + n * 9000);
        s.pes(90000 + n * 9000, mpeg2());
      }
      feed(d, s, used);
    };
    if (seal_first)
      receive();
    CHECK_EQ(kirino_dvr_complete_catch_up(d, &selection,
                                          KirinoTime{position.ts.pts90k, 90000, 0, true},
                                          KirinoTime{22500, 90000, 0, true}, &edge, nullptr),
             KIRINO_OK);
    CHECK_EQ(edge.completed, !seal_first);
    CHECK_EQ(edge.reason, seal_first ? KIRINO_DVR_FUTURE_LIMIT : KIRINO_DVR_AVAILABLE);
    if (!seal_first) {
      receive();
      CHECK_EQ(d->window.state, KIRINO_DVR_ROLLING);
      CHECK_EQ(d->window.reason, KIRINO_DVR_AVAILABLE);
    }
    kirino_dvr_release(d);
  }
}

void test_catch_up_compares_fractional_ticks_and_reports_gap() {
  auto d = make_dvr(128, 32);
  Stream s;
  for (uint64_t n = 0; n < 4; ++n) {
    s.headers();
    s.pcr(90000 + n * 9000);
    s.pes(90000 + n * 9000, mpeg2());
  }
  size_t used = 0;
  feed(d, s, used);
  auto position = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(d, &position, &window, nullptr), KIRINO_OK);
  KirinoDVRPlaybackSelection selection{position, true, false, 0x101, 0};
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &edge, nullptr), KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
  CHECK(!edge.gap.valid);
  const auto first = edge.begin.ts.pts90k;
  const auto last = edge.edge.ts.pts90k;
  CHECK(last - first > 9000);
  const KirinoTime tolerance{9000, 90000, 0, true};
  CHECK_EQ(kirino_dvr_complete_catch_up(d, &selection, {first * 2 - 18001, 180000, 0, true},
                                        tolerance, &edge, nullptr),
           KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_POSITION_EVICTED);
  CHECK(!edge.completed);
  CHECK_EQ(kirino_dvr_complete_catch_up(d, &selection, {last * 2 + 18001, 180000, 0, true},
                                        tolerance, &edge, nullptr),
           KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  CHECK(!edge.completed);
  CHECK(edge.gap.valid);
  CHECK_EQ(edge.gap.timescale, 90000);
  CHECK_EQ(edge.gap.value, -9000);
  CHECK_EQ(kirino_dvr_complete_catch_up(d, &selection, {last - 9000, 90000, 0, true}, tolerance,
                                        &edge, nullptr),
           KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
  CHECK(edge.completed);
  CHECK_EQ(edge.gap.value, 9000);
  kirino_dvr_release(d);
}

void test_video_rap_retains_original_audio_pce() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  auto pmt = si_test::section(2, 100, 0, 0, 0,
                              {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0});
  s.add(0x100, pmt);
  s.pcr(90000);
  auto pce = s.pes(90000, pce_adts(), 0x102);
  s.pes(90000, mpeg2());
  s.add(0, si_test::pat());
  s.add(0x100, pmt);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  const auto &point = d->ts_index()->points().back();
  CHECK(point.video);
  CHECK_LE(point.bootstrap->begin, pce);
  CHECK_EQ(point.bootstrap->begin, 0u);
  kirino_dvr_release(d);
}

void test_pat_transport_identity_never_reuses_service_or_bootstrap() {
  auto d = make_dvr(128, 32);
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  auto before = d->ts_index()->points().back();
  auto boundary = used;
  s.add(0, si_test::section(0, 43, 0, 0, 0, {0, 100, 0xe1, 0}));
  auto pmt = si_test::pmt();
  pmt[12] = 2;
  pmt.resize(pmt.size() - 4);
  si_test::checksum(pmt);
  s.add(0x100, pmt);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s, used);
  auto after = d->ts_index()->points().back();
  CHECK(d->ts_index()->position(before).service.value !=
        d->ts_index()->position(after).service.value);
  CHECK_EQ(d->index->boundary_end(d->ts_index()->position(before).service,
                                  d->ts_index()->position(before).timeline_epoch, UINT64_MAX),
           boundary);
  CHECK(after.bootstrap->begin >= boundary);
  CHECK_EQ(d->index->range_count(), 2u);
  KirinoDVRPlaybackSelection selection{d->ts_index()->position(before), true, false, 0x101, 0};
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &edge, nullptr), KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_TIMELINE_BOUNDARY);
  kirino_dvr_release(d);
}

void test_trim_matches_bootstrap_filter_after_append_and_empty() {
  auto d = make_dvr(1024);
  Stream s;
  size_t used = 0;
  for (unsigned batch = 0; batch < 3; ++batch) {
    for (unsigned n = 0; n < 12; ++n) {
      auto pts = 90000 + (batch * 12 + n) * 9000;
      s.headers();
      s.pcr(pts);
      s.pes(pts, n % 3 ? Bytes{0, 0, 1, 0, 0, 0x17, 0xff, 0xf8} : mpeg2());
    }
    feed(d, s, used);
    auto expected = d->ts_index()->points();
    CHECK(!expected.empty());
    for (uint64_t begin = batch ? expected.front().bootstrap->begin : 0; begin <= used;
         begin += 188) {
      std::erase_if(expected, [&](const auto &p) { return p.pes_offset < begin; });
      for (auto &p : expected)
        if (p.bootstrap && p.bootstrap->begin < begin)
          p.bootstrap.reset();
      d->ts_index()->trim(begin);
      CHECK_EQ(d->ts_index()->points().size(), expected.size());
      for (size_t i = 0; i < expected.size(); ++i) {
        CHECK_EQ(d->ts_index()->points()[i].pes_offset, expected[i].pes_offset);
        CHECK_EQ(d->ts_index()->points()[i].bootstrap.has_value(),
                 expected[i].bootstrap.has_value());
      }
    }
    CHECK(d->ts_index()->points().empty());
  }
  kirino_dvr_release(d);
}

void test_active_window_observations_report_latest_completed_pes() {
  auto d = make_dvr(64, 64);
  Stream s;
  size_t used = 0;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  feed(d, s, used);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(d, &pos, &window, nullptr), KIRINO_OK);
  auto before = window.playable_end;
  s.pes(99000, mpeg2());
  feed(d, s, used);
  auto check = [&] {
    auto expected = d->index->playable_end(d->read_begin(), d->read_end());
    CHECK_EQ(kirino_dvr_window(d, &window), KIRINO_OK);
    CHECK_EQ(window.playable_end, expected);
    auto saved = snapshot(d);
    CHECK_EQ(kirino_dvr_snapshot_view(saved.get())->window.playable_end, expected);
  };
  check();
  CHECK_GT(window.playable_end, before);
  s.pes(102000, mpeg2());
  feed(d, s, used);
  {
    auto saved = snapshot(d);
    auto expected = d->index->playable_end(d->read_begin(), d->read_end());
    CHECK_EQ(kirino_dvr_snapshot_view(saved.get())->window.playable_end, expected);
    CHECK_GT(expected, window.playable_end);
  }
  check();
  before = window.playable_end;
  s.pes(108000, mpeg2(), 0x101, true);
  feed(d, s, used);
  check();
  CHECK_EQ(window.playable_end, before);
  for (unsigned n = 0; n < 70; ++n)
    s.add(0x1fff, {});
  feed(d, s, used);
  check();
  CHECK_EQ(window.state, KIRINO_DVR_SEALED);
  kirino_dvr_release(d);
}

void check_aac_fragments(const Bytes &frame, size_t first, size_t chunk) {
  auto d = make_dvr(4096);
  Stream s;
  Bytes elementary;
  for (unsigned n = 0; n < 24; ++n)
    elementary.insert(elementary.end(), frame.begin(), frame.end());
  size_t cursor = 0;
  uint64_t part = 0;
  while (cursor < elementary.size()) {
    auto count = std::min(elementary.size() - cursor, part ? chunk : first);
    s.headers(0, 0x0f);
    s.pcr(90000 + part * 1920);
    s.pes(90000 + part * 1920,
          Bytes(elementary.begin() + cursor, elementary.begin() + cursor + count));
    cursor += count;
    ++part;
  }
  size_t used = 0;
  feed(d, s, used);
  CHECK(!d->ts_index()->points().empty());
  CHECK(d->ts_index()->points().back().random_access());
  CHECK_GT(d->ts_index()->points().back().bootstrap->begin, s.bytes.size() / 2);
  CHECK_LE(d->index->resident_bytes(), d->limits.max_index_bytes);
  kirino_dvr_release(d);
}

void test_aac_adts_frame_spans_pes_boundaries() {
  check_aac_fragments(stereo_adts(), 400, 400);
  check_aac_fragments(stereo_adts(1024, true), 400, 400);
}

void test_aac_large_pes_and_maximum_frames_keep_stream_provenance() {
  check_aac_fragments(stereo_adts(), 3, 16384);
  check_aac_fragments(stereo_adts(8191), 400, 400);
}

void test_aac_adts_header_spans_pes_boundaries() {
  for (size_t split = 1; split < 9; ++split)
    check_aac_fragments(stereo_adts(1024, true), split, 400);
}

void test_aac_pce_spans_pes_boundaries() { check_aac_fragments(pce_adts(), 3, 5); }

void test_aac_partial_frame_is_discarded_on_gap() {
  kirino::dvr::AACFrameProbe probe;
  auto frame = stereo_adts();
  probe.append(std::span(frame).first(512), {188, 0, 1});
  probe.append(std::span(frame).subspan(512), {376, 188, 2});
  CHECK(!probe.proof().random_access);
  probe.append(frame, {564, 376, 2});
  CHECK(!probe.proof().random_access);
  probe.append(frame, {752, 564, 2});
  CHECK(probe.proof().random_access);
  CHECK_EQ(probe.proof().bootstrap_offset, 564u);
  probe.append(Bytes(32, 0x55), {940, 752, 2});
  CHECK(!probe.proof().random_access);
  probe.append(frame, {1128, 940, 2});
  CHECK(!probe.proof().random_access);
  probe.append(frame, {1316, 1128, 2});
  CHECK(probe.proof().random_access);
}

void test_aac_false_sync_and_partial_eof_do_not_create_proof() {
  kirino::dvr::AACFrameProbe probe;
  auto frame = stereo_adts();
  auto invalid = frame;
  invalid[2] |= 0x3c;
  probe.append(invalid, {188, 0, 1});
  CHECK(!probe.proof().random_access);
  probe.append(frame, {376, 188, 1});
  CHECK(!probe.proof().random_access);
  probe.append(std::span(frame).first(100), {564, 376, 1});
  CHECK(!probe.proof().random_access);
  probe.append(std::span(frame).subspan(100), {752, 564, 1});
  CHECK(probe.proof().random_access);
  CHECK_EQ(probe.proof().bootstrap_offset, 376u);
}

void test_aac_framing_obeys_fixed_budget() {
  auto d = make_dvr(4096);
  Stream s;
  auto frame = stereo_adts();
  size_t cursor = 0, used = 0;
  uint64_t received = 0;
  for (uint64_t n = 0; n < 19000; ++n) {
    Bytes fragment;
    fragment.reserve(400);
    for (unsigned k = 0; k < 400; ++k) {
      fragment.push_back(frame[cursor]);
      cursor = (cursor + 1) % frame.size();
    }
    s.headers(0, 0x0f);
    s.pcr(90000 + n * 1920);
    s.pes(90000 + n * 1920, fragment);
    if (n % 64 == 63 || n == 18999) {
      CHECK_EQ(kirino_dvr_feed(d, s.bytes.data(), s.bytes.size(), received, nullptr), KIRINO_OK);
      received += s.bytes.size();
      s.bytes.clear();
    }
  }
  CHECK_GT(received, 20u * 1024 * 1024);
  CHECK(!d->ts_index()->points().empty());
  CHECK_GT(d->ts_index()->points().back().bootstrap->begin, received - 65536);
  CHECK_LE(d->index->resident_bytes(), d->limits.max_index_bytes);
  CHECK_LE(d->ts_index()->points().size(), d->limits.max_index_entries);
  kirino_dvr_release(d);
}

void test_periodic_pce_and_video_rap_do_not_drop_completed_pes_receipts() {
  auto d = make_dvr(4096, 0, 6 * 188);
  Stream s;
  size_t used = 0;
  std::vector<uint64_t> offsets;
  auto pmt = si_test::section(2, 100, 0, 0, 0,
                              {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0});
  for (uint64_t n = 0; n < 8; ++n) {
    auto pts = 90000 + n * 9000;
    s.add(0, si_test::pat());
    s.add(0x100, pmt);
    s.pcr(pts);
    offsets.push_back(s.pes(pts, pce_adts(), 0x102));
    offsets.push_back(s.pes(pts, mpeg2()));
    for (unsigned k = 0; k < 8; ++k)
      s.add(0x1fff, {});
    offsets.push_back(s.pes(pts + 3000, Bytes{0, 0, 1, 0, 0, 0x17, 0xff, 0xf8}));
    offsets.push_back(s.pes(pts + 4000, Bytes{0xff, 0xf1, 0x4c, 0, 0x01, 0x1f, 0xfc, 0xe0}, 0x102));
  }
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 32u);
  for (size_t n = 0; n < offsets.size(); ++n)
    CHECK_EQ(d->ts_index()->points()[n].pes_offset, offsets[n]);
  kirino_dvr_release(d);
}

void test_aac_private_bit_does_not_change_frame_configuration() {
  auto first = stereo_adts();
  auto second = first;
  second[2] ^= 2;
  first.insert(first.end(), second.begin(), second.end());
  check_aac_fragments(first, 400, 400);
  auto pce = pce_adts();
  auto next = pce;
  next[2] ^= 2;
  pce.insert(pce.end(), next.begin(), next.end());
  check_aac_fragments(pce, 3, 5);
  kirino::dvr::AACFrameProbe probe;
  auto config = pce_adts();
  probe.append(config, {188, 0, 1});
  probe.append(config, {376, 188, 1});
  CHECK(probe.proof().random_access);
  probe.append(Bytes{0xff, 0xf1, 0x4e, 0, 0x01, 0x1f, 0xfc, 0xe0}, {564, 376, 1});
  CHECK(probe.proof().random_access);
  CHECK_EQ(probe.proof().bootstrap_offset, 188u);
}

void test_snapshot_charges_actual_fragmented_ranges() {
  auto d = make_dvr(1024);
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.pcr(180000, 0, true);
  s.headers();
  s.pcr(180000);
  s.pes(180000, mpeg2());
  s.add(0, si_test::section(0, 43, 0, 0, 0, {0, 100, 0xe1, 0}));
  auto pmt = si_test::pmt();
  pmt[12] = 2;
  pmt.resize(pmt.size() - 4);
  si_test::checksum(pmt);
  s.add(0x100, pmt);
  s.pcr(270000);
  s.pes(270000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  auto count = d->index->range_count();
  CHECK_EQ(count, 3u);
  std::array<KirinoDVRRange, 3> ranges{};
  d->index->copy_ranges(0, UINT64_MAX, ranges);
  CHECK(ranges[0].begin.timeline_epoch != ranges[1].begin.timeline_epoch);
  CHECK(ranges[1].begin.service.value != ranges[2].begin.service.value);
  auto snap = snapshot(d);
  CHECK_EQ(kirino_dvr_snapshot_view(snap.get())->range_count, 3u);
  CHECK_EQ(d->snapshots->used(), sizeof(KirinoDVRSnapshot) + 3 * sizeof(KirinoDVRRange));
  auto &points = const_cast<std::deque<kirino::dvr::AccessPoint> &>(d->ts_index()->points());
  points.back().pts = INT64_MAX;
  CHECK_EQ(d->index->range_count(), 2u);
  points.front().bootstrap.reset();
  CHECK_EQ(d->index->range_count(), 1u);
  d->ts_index()->trim(used);
  CHECK_EQ(d->index->range_count(), 0u);
  CHECK_EQ(kirino_dvr_snapshot_view(snap.get())->range_count, 3u);
  kirino_dvr_release(d);
}

void test_automatic_index_limit_resolves_once_and_preserves_explicit_limits() {
  for (uint64_t entries : {uint64_t(KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES), uint64_t(512),
                           uint64_t(8192), uint64_t(32768)}) {
    auto l = write_limits();
    l.max_total_bytes = 8 * 1024 * 1024;
    l.max_index_bytes = 2 * 1024 * 1024;
    l.max_index_entries = entries;
    KirinoDVR *d = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
    const auto expected = entries == KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES ? 11915u : entries;
    KirinoDVRStatus status{};
    CHECK_EQ(kirino_dvr_status(d, &status), KIRINO_OK);
    CHECK_EQ(status.limits.max_index_entries, expected);
    CHECK_EQ(kirino_dvr_restart_bound(d, {901}, 3, 4, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_status(d, &status), KIRINO_OK);
    CHECK_EQ(status.limits.max_index_entries, expected);
    kirino_dvr_release(d);
  }
  auto l = write_limits();
  l.max_index_entries = 0;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_INVALID_DATA);
  CHECK(!d);
}

void test_automatic_count_keeps_byte_budget_and_explicit_small_count_hard() {
  for (bool automatic : {false, true}) {
    auto l = write_limits();
    l.max_total_bytes = 32 * 1024 * 1024;
    l.max_past_bytes = 4 * 1024 * 1024;
    l.max_future_bytes = 16 * 1024 * 1024;
    l.max_index_bytes = 2 * 1024 * 1024;
    l.max_index_entries = automatic ? KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES : 512;
    KirinoDVR *d = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
    Stream input;
    size_t used = 0;
    for (uint64_t n = 0; n < 4; ++n) {
      input.headers();
      input.pcr(90000 + n * 90);
      input.pes(90000 + n * 90, mpeg2());
    }
    feed(d, input, used);
    auto saved = snapshot(d);
    auto anchor = kirino_dvr_snapshot_view(saved.get())->ranges[0].begin;
    KirinoDVRWindowResult window{};
    CHECK_EQ(enter_window(d, &anchor, &window, nullptr), KIRINO_OK);
    const unsigned count = automatic ? 12000 : 600;
    for (uint64_t n = 4; n < count; ++n) {
      input.headers();
      input.pcr(90000 + n * 90);
      input.pes(90000 + n * 90, mpeg2());
    }
    feed(d, input, used);
    KirinoDVRStatus status{};
    CHECK_EQ(kirino_dvr_status(d, &status), KIRINO_OK);
    CHECK_EQ(status.last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
    const auto &resource = status.last_history_end.detail.resource;
    CHECK_EQ(resource.kind, KIRINO_DVR_RESOURCE_INDEX);
    CHECK_EQ(resource.unit, automatic ? KIRINO_DVR_UNIT_BYTES : KIRINO_DVR_UNIT_COUNT);
    CHECK_EQ(resource.limit, automatic ? l.max_index_bytes : 512);
    CHECK_LE(resource.used, resource.limit);
    if (automatic)
      CHECK_GT(d->ts_index()->points().size(), 8192u);
    else
      CHECK_EQ(d->ts_index()->points().size(), 512u);
    auto retained = snapshot(d);
    CHECK_EQ(kirino_dvr_snapshot_view(retained.get())->range_count, 1u);
    kirino_dvr_release(d);
  }
}

void check_fixed_window_index_capacity(unsigned count, uint64_t index_bytes,
                                       uint64_t index_entries) {
  auto l = write_limits();
  l.max_total_bytes = 32 * 1024 * 1024;
  l.max_past_bytes = 4 * 1024 * 1024;
  l.max_future_bytes = 8 * 1024 * 1024;
  l.max_index_bytes = index_bytes;
  l.max_index_entries = index_entries;
  l.max_export_pin_bytes = 8 * 1024 * 1024;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
  Stream input;
  size_t used = 0;
  std::vector<uint64_t> offsets;
  const auto append = [&](unsigned first, unsigned end) {
    for (uint64_t n = first; n < end; ++n) {
      input.headers();
      input.pcr(90000 + n * 90);
      offsets.push_back(input.pes(90000 + n * 90, mpeg2()));
    }
    feed(d, input, used);
  };
  append(0, 4);
  auto initial = snapshot(d);
  auto anchor = kirino_dvr_snapshot_view(initial.get())->ranges[0].begin;
  KirinoDVRWindowResult window{};
  CHECK_EQ(enter_window(d, &anchor, &window, nullptr), KIRINO_OK);
  append(4, count);
  KirinoDVRStatus status{};
  CHECK_EQ(kirino_dvr_status(d, &status), KIRINO_OK);
  if (status.window.state != KIRINO_DVR_ACTIVE)
    std::cerr << "TS index byte proof ended kind=" << status.last_history_end.kind
              << " resource=" << status.last_history_end.detail.resource.kind
              << " unit=" << status.last_history_end.detail.resource.unit
              << " used=" << status.last_history_end.detail.resource.used
              << " limit=" << status.last_history_end.detail.resource.limit << '\n';
  CHECK_EQ(status.window.state, KIRINO_DVR_ACTIVE);
  CHECK_EQ(status.limits.max_index_entries,
           index_entries == KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES ? 11915u : index_entries);
  CHECK_EQ(d->ts_index()->points().size(), offsets.size());
  auto saved = snapshot(d);
  const auto &range = kirino_dvr_snapshot_view(saved.get())->ranges[0];
  CHECK_EQ(range.begin.ts.pts90k, 90000);
  CHECK_EQ(range.end.ts.pts90k, 90000 + (count - 1) * 90 + 1);
  for (auto n : {0u, count / 2, count - 1}) {
    KirinoDVRSourcePosition proof{3, 4, {{901}, 1}, 100, offsets[n], 90000 + n * 90};
    KirinoDVRPositionResult resolved{};
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &resolved, nullptr), KIRINO_OK);
    CHECK_EQ(resolved.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(resolved.position.ts.pes_offset, offsets[n]);
    CHECK_EQ(resolved.position.ts.pts90k, 90000 + n * 90);
    CHECK_EQ(resolved.position.index_revision, n + 1);
    KirinoDVRReaderResult reader{};
    CHECK_EQ(kirino_dvr_reader_create(d, &resolved.position, &reader, nullptr), KIRINO_OK);
    CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(reader.clock.bootstrap_begin, n * 4 * 188);
    std::array<uint8_t, 188> bytes{};
    auto source = kirino_dvr_reader_source(reader.reader);
    auto read = source.read(reader.reader, bytes.data(), bytes.size());
    CHECK_EQ(read.status, KIRINO_OK);
    CHECK_EQ(read.count, bytes.size());
    CHECK(
        std::equal(bytes.begin(), bytes.end(), input.bytes.begin() + reader.clock.bootstrap_begin));
    CHECK_EQ(source.seek(reader.reader, reader.clock.bootstrap_begin, KIRINO_SEEK_SET).status,
             KIRINO_OK);
    kirino_dvr_reader_release(reader.reader);
  }
  Directory dir;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(d, &range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), input.bytes);
  CHECK_EQ(kirino_ts_write_result_view(result)->actual_range.end.index_revision, count);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_release(d);
}

void test_pat_service_reappearance_keeps_shared_identity_timelines_separate() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  auto before = d->ts_index()->position(d->ts_index()->points().front());
  KirinoAnalysisConfig config{};
  config.identity = kirino_dvr_identity(d);
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto observer = si_test::analysis(&config);
  si_test::Input initial;
  initial.add(0, si_test::pat());
  initial.add(0x100, si_test::pmt());
  initial.pad();
  si_test::feed(observer.get(), initial);
  KirinoDVRReaderResult old_reader{};
  CHECK_EQ(kirino_dvr_reader_create(d, &before, &old_reader, nullptr), KIRINO_OK);
  CHECK(old_reader.reader);
  auto removed = used;
  s.add(0, si_test::section(0, 42, 1, 0, 0, {}));
  feed(d, s, used);
  auto readded = used;
  s.add(0, si_test::pat(2));
  auto pmt = si_test::pmt();
  pmt[12] = 2;
  pmt.resize(pmt.size() - 4);
  si_test::checksum(pmt);
  s.add(0x100, pmt);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 2u);
  auto after = d->ts_index()->position(d->ts_index()->points().back());
  CHECK_EQ(before.service.value, after.service.value);
  CHECK(before.timeline_epoch != after.timeline_epoch);
  CHECK(d->ts_index()->points().back().bootstrap);
  CHECK(d->ts_index()->points().back().bootstrap->begin >= readded);
  auto current = snapshot(d);
  auto view = kirino_dvr_snapshot_view(current.get());
  CHECK_EQ(view->range_count, 2u);
  CHECK_EQ(view->ranges[0].begin.timeline_epoch, before.timeline_epoch);
  CHECK_EQ(view->ranges[0].end.ts.pes_offset, before.ts.pes_offset);
  CHECK_EQ(view->ranges[1].begin.timeline_epoch, after.timeline_epoch);
  CHECK_EQ(view->ranges[1].begin.ts.pes_offset, after.ts.pes_offset);
  CHECK_EQ(d->index->boundary_end(before.service, before.timeline_epoch, UINT64_MAX), removed);
  CHECK_EQ(d->index->boundary_end(after.service, after.timeline_epoch, used), used);
  std::vector<KirinoTSSavedRange> intervals;
  CHECK(d->ts_index()->history_intervals(before, 0, used, intervals, 8));
  CHECK_EQ(intervals.size(), 2u);
  CHECK_EQ(intervals[0].transport_epoch, before.timeline_epoch);
  CHECK_EQ(intervals[0].begin_offset, 0u);
  CHECK_EQ(intervals[0].end_offset, removed);
  CHECK_EQ(intervals[1].transport_epoch, after.timeline_epoch);
  CHECK_EQ(intervals[1].begin_offset, removed);
  CHECK_EQ(intervals[1].end_offset, used);
  Bytes bytes(s.bytes.size());
  auto old_source = kirino_dvr_reader_source(old_reader.reader);
  auto old_read = old_source.read(old_source.context, bytes.data(), bytes.size());
  CHECK_EQ(old_read.status, KIRINO_OK);
  CHECK_GT(old_read.count, 0u);
  CHECK_EQ(old_read.physical_offset + old_read.count, removed);
  CHECK(std::equal(bytes.begin(), bytes.begin() + old_read.count,
                   s.bytes.begin() + old_read.physical_offset));
  old_read = old_source.read(old_source.context, bytes.data(), bytes.size());
  CHECK_EQ(old_read.status, KIRINO_SOURCE_CHANGED);
  CHECK_EQ(old_read.count, 0u);
  CHECK_EQ(kirino_dvr_reader_reason(old_reader.reader), KIRINO_DVR_TIMELINE_BOUNDARY);
  KirinoDVRReaderResult new_reader{};
  CHECK_EQ(kirino_dvr_reader_create(d, &after, &new_reader, nullptr), KIRINO_OK);
  CHECK(new_reader.reader);
  auto new_source = kirino_dvr_reader_source(new_reader.reader);
  auto new_read = new_source.read(new_source.context, bytes.data(), bytes.size());
  CHECK_EQ(new_read.status, KIRINO_OK);
  CHECK_GT(new_read.count, 0u);
  CHECK(new_read.physical_offset >= readded);
  CHECK_EQ(new_read.physical_offset + new_read.count, used);
  CHECK(std::equal(bytes.begin(), bytes.begin() + new_read.count,
                   s.bytes.begin() + new_read.physical_offset));
  kirino_dvr_reader_release(new_reader.reader);
  kirino_dvr_reader_release(old_reader.reader);
  kirino_dvr_release(d);
}

void test_history_intervals_keep_epochs_after_another_service_is_added() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  size_t used = 0;
  feed(d, s, used);
  auto before = d->ts_index()->position(d->ts_index()->points().front());
  s.add(0, si_test::section(0, 42, 1, 0, 0, {0, 100, 0xe1, 0, 0, 200, 0xe2, 0}));
  s.add(0x200, si_test::section(2, 200, 0, 0, 0, {0xe2, 1, 0xf0, 0, 2, 0xe2, 1, 0xf0, 0}));
  s.pcr(135000, 0, false, 0x201);
  s.pes(135000, mpeg2(), 0x201);
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 2u);
  auto other = d->ts_index()->position(d->ts_index()->points().back());
  CHECK(before.service.value != other.service.value);
  auto discontinuity = used;
  s.pcr(180000, 0, true);
  s.pes(180000, mpeg2());
  feed(d, s, used);
  CHECK_EQ(d->ts_index()->points().size(), 3u);
  auto after = d->ts_index()->position(d->ts_index()->points().back());
  CHECK_EQ(before.service.value, after.service.value);
  CHECK(before.timeline_epoch != after.timeline_epoch);
  CHECK(other.timeline_epoch != after.timeline_epoch);
  std::vector<KirinoTSSavedRange> intervals;
  CHECK(d->ts_index()->history_intervals(before, 0, used, intervals, 8));
  CHECK_EQ(intervals.size(), 2u);
  CHECK_EQ(intervals[0].transport_epoch, before.timeline_epoch);
  CHECK_EQ(intervals[0].begin_offset, 0u);
  CHECK_EQ(intervals[0].end_offset, discontinuity);
  CHECK_EQ(intervals[1].transport_epoch, after.timeline_epoch);
  CHECK_EQ(intervals[1].begin_offset, discontinuity);
  CHECK_EQ(intervals[1].end_offset, used);
  kirino_dvr_release(d);
}

void test_pat_service_reappearance_after_boundary_trim_keeps_epoch_unique() {
  for (bool trim_boundary : {false, true}) {
    auto d = make_dvr();
    Stream s;
    s.headers();
    s.pcr(90000);
    s.pes(90000, mpeg2());
    size_t used = 0;
    feed(d, s, used);
    auto before = d->ts_index()->position(d->ts_index()->points().front());
    KirinoAnalysisConfig config{};
    config.identity = kirino_dvr_identity(d);
    config.mode = KIRINO_ANALYSIS_CONTINUOUS;
    auto observer = si_test::analysis(&config);
    si_test::Input initial;
    initial.add(0, si_test::pat());
    initial.add(0x100, si_test::pmt());
    initial.pad();
    si_test::feed(observer.get(), initial);
    auto removed = used;
    s.add(0, si_test::section(0, 42, 1, 0, 0, {}));
    feed(d, s, used);
    std::vector<KirinoTSSavedRange> intervals;
    CHECK(d->ts_index()->history_intervals(before, 0, used, intervals, 8));
    CHECK_EQ(intervals.size(), 2u);
    auto reserved_epoch = intervals.back().transport_epoch;
    CHECK(reserved_epoch != before.timeline_epoch);
    auto retained = removed + (trim_boundary ? 188 : 0);
    d->ts_index()->trim(retained);
    CHECK(d->ts_index()->points().empty());
    CHECK_EQ(d->index->boundary_end(before.service, before.timeline_epoch, used),
             trim_boundary ? used : removed);
    auto readded = used;
    s.add(0, si_test::pat(2));
    auto pmt = si_test::pmt();
    pmt[12] = 2;
    pmt.resize(pmt.size() - 4);
    si_test::checksum(pmt);
    s.add(0x100, pmt);
    s.pcr(180000);
    s.pes(180000, mpeg2());
    // Keep the index retention position fixed; DVR feed would use the unchanged store begin.
    for (auto offset = readded; offset < s.bytes.size(); offset += 188)
      d->ts_index()->observe(std::span<const uint8_t>(s.bytes).subspan(offset, 188), offset, offset,
                             188, retained);
    CHECK_EQ(d->ts_index()->points().size(), 1u);
    auto after = d->ts_index()->position(d->ts_index()->points().front());
    CHECK_EQ(before.service.value, after.service.value);
    CHECK(before.timeline_epoch != after.timeline_epoch);
    if (trim_boundary)
      CHECK(after.timeline_epoch > reserved_epoch);
    else
      CHECK_EQ(after.timeline_epoch, reserved_epoch);
    CHECK(d->ts_index()->points().front().bootstrap);
    CHECK(d->ts_index()->points().front().bootstrap->begin >= readded);
    CHECK_EQ(d->index->boundary_end(after.service, after.timeline_epoch, s.bytes.size()),
             s.bytes.size());
    CHECK_EQ(d->index->range_count(retained, s.bytes.size()), 1u);
    CHECK(d->ts_index()->history_intervals(after, readded, s.bytes.size(), intervals, 8));
    CHECK_EQ(intervals.size(), 1u);
    CHECK_EQ(intervals.front().transport_epoch, after.timeline_epoch);
    CHECK_EQ(intervals.front().begin_offset, readded);
    CHECK_EQ(intervals.front().end_offset, s.bytes.size());
    kirino_dvr_release(d);
  }
}

int main() {
  try {
    test_automatic_index_limit_resolves_once_and_preserves_explicit_limits();
    test_automatic_count_keeps_byte_budget_and_explicit_small_count_hard();
    check_fixed_window_index_capacity(9000, 2 * 1024 * 1024, KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES);
    check_fixed_window_index_capacity(4300, 1024 * 1024, 32768);
    test_snapshot_charges_actual_fragmented_ranges();
    test_repeated_pid_cannot_turn_first_unsupported_stream_into_aac();
    test_repeated_complete_tables_replace_evicted_bootstrap_occurrence();
    test_duplicate_with_updated_pcr_preserves_timeline();
    test_duplicate_with_non_pcr_changes_still_ends_timeline();
    test_wrap_reordered_pts_and_discontinuity_ranges();
    test_unproven_final_pes_is_not_a_seek_point();
    test_open_gop_preroll_does_not_present_unresolved_leading_b_frames();
    test_mpeg2_h264_aac_bootstrap_uses_original_packets();
    test_pts_prefix_tolerance_preserves_dvr_ranges_and_original_positions();
    test_non_rap_complete_pes_extends_playable_range();
    test_cc_gap_and_scrambled_pes_do_not_join_old_clock();
    test_pce_original_packet_is_part_of_later_audio_bootstrap();
    test_same_version_table_reuses_parsed_owner_and_reports_new_offsets();
    test_bad_crc_and_split_pes_never_invent_bootstrap();
    test_snapshot_distinguishes_reserved_index_from_resident_bytes();
    test_multisection_pat_waits_for_complete_matching_version();
    test_disabled_dvr_builds_no_history_index();
    test_split_pmt_occurrence_includes_all_original_packets();
    test_retained_snapshot_quota_recovers_after_release();
    test_audio_rap_cannot_replace_video_bootstrap();
    test_selected_edge_requires_both_completed_tracks();
    test_pat_transport_identity_never_reuses_service_or_bootstrap();
    test_pat_service_reappearance_keeps_shared_identity_timelines_separate();
    test_history_intervals_keep_epochs_after_another_service_is_added();
    test_pat_service_reappearance_after_boundary_trim_keeps_epoch_unique();
    test_future_limit_and_catch_up_completion_are_serialized();
    test_catch_up_compares_fractional_ticks_and_reports_gap();
    test_video_rap_retains_original_audio_pce();
    test_trim_matches_bootstrap_filter_after_append_and_empty();
    test_active_window_observations_report_latest_completed_pes();
    test_aac_adts_frame_spans_pes_boundaries();
    test_aac_adts_header_spans_pes_boundaries();
    test_aac_pce_spans_pes_boundaries();
    test_aac_partial_frame_is_discarded_on_gap();
    test_aac_false_sync_and_partial_eof_do_not_create_proof();
    test_aac_framing_obeys_fixed_budget();
    test_periodic_pce_and_video_rap_do_not_drop_completed_pes_receipts();
    test_aac_private_bit_does_not_change_frame_configuration();
    test_aac_large_pes_and_maximum_frames_keep_stream_provenance();
    std::cout << "dvr_index: 44 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
