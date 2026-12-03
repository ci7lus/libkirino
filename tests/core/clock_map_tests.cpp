// SPDX-License-Identifier: MPL-2.0
#include "clock_fixture.hpp"
#include "timing/clock_map.hpp"
#include <iostream>
#include <kirino/recording.h>
using namespace clock_test;

static void publication_preserves_retained_pcr_floor() {
  auto a = analysis_clock();
  auto publication = [&] {
    KirinoClockPublication *raw = nullptr;
    CHECK_EQ(kirino_analysis_clock_publication(a.get(), &raw), KIRINO_OK);
    return std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)>(
        raw, kirino_clock_publication_release);
  };
  CHECK(!publication()->observation_floor);
  Stream s;
  s.headers();
  auto first = s.bytes.size() + 6;
  s.pcr(900000);
  feed(a.get(), s);
  auto retained = publication();
  CHECK_EQ(*retained->observation_floor, first);
  Stream more;
  more.cc = s.cc;
  for (uint64_t n = 1; n <= 40; ++n)
    more.pcr(900000 + n * 9000);
  feed(a.get(), more, s.bytes.size());
  CHECK(*publication()->observation_floor > first);
  CHECK_EQ(*retained->observation_floor, first);
}

static void packet_observation_uses_bracketing_pcr() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  auto offset = s.pes(904500);
  s.pcr(909000);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  const auto &v = *kirino_clock_snapshot_view(c.get());
  const auto &e = *v.points[0].stamp.evidence;
  auto time = a->ts()->clocks->observation_time(offset, e);
  CHECK(time.valid);
  CHECK_EQ(time.value, v.intervals[0].value.ts.end.value);
  CHECK(!a->ts()->clocks->observation_time(0, e).valid);
  CHECK(!a->ts()->clocks->observation_time(s.bytes.size(), e).valid);
  auto foreign = analysis_clock();
  feed(foreign.get(), s);
  CHECK(!foreign->ts()->clocks->observation_time(offset, e).valid);
}

static void bracketed_utc_has_bounds_and_physical_evidence() {
  for (size_t stride : {188, 192, 204}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000);
    auto pos = s.pes(904500);
    s.utc();
    s.pcr(909000);
    auto wrapped = wrap(s.bytes, stride);
    CHECK_EQ(kirino_analysis_feed(a.get(), wrapped.data(), wrapped.size(), 500), KIRINO_OK);
    auto c = snapshot_clock(a.get());
    auto &v = *kirino_clock_snapshot_view(c.get());
    CHECK_EQ(v.point_count, 1u);
    auto &p = v.points[0];
    CHECK_EQ(p.physical_offset, 500 + pos / 188 * stride + (stride == 192 ? 4 : 0));
    CHECK_EQ(p.utc_lower.value, 950000);
    CHECK_EQ(p.utc_upper.value, 2050000);
    CHECK(p.utc_lower.valid);
    CHECK_EQ(p.state, KIRINO_PROJECTION_KNOWN);
    CHECK(!v.recording_origin.lower_utc.valid);
    CHECK_EQ(v.interval_count, 1u);
    CHECK_EQ(v.anchor_count, 1u);
    auto saved = p.stamp;
    KirinoAcquisitionSummary q{};
    kirino_analysis_query(a.get(), &q);
    CHECK_EQ(q.clock_mapping.state, KIRINO_ACQUISITION_AVAILABLE);
    a.reset();
    CHECK(saved.evidence);
    CHECK_EQ(v.points[0].utc_upper.value, 2050000);
  }
}

static void pcr_reserved_bits_do_not_discard_clock_evidence() {
  for (uint8_t reserved : {0x00, 0x2a, 0x7e}) {
    auto a = analysis_clock();
    Stream s;
    auto pcr = [&](uint64_t base, bool discontinuity = false) {
      const auto offset = s.pcr(base, 299, discontinuity);
      s.bytes[offset + 10] = (s.bytes[offset + 10] & 0x81) | reserved;
    };
    s.headers();
    pcr(900001);
    s.pes(904500);
    s.utc();
    pcr(909001);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(c.get());
    CHECK_EQ(v.interval_count, 1u);
    CHECK_EQ(v.anchor_count, 1u);
    CHECK_EQ(v.point_count, 1u);
    CHECK_EQ(v.intervals[0].value.ts.begin.value, 10000022);
    CHECK_EQ(v.intervals[0].value.ts.end.value, 10100022);
    CHECK_EQ(v.points[0].state, KIRINO_PROJECTION_KNOWN);
    CHECK_EQ(v.points[0].utc_lower.value, 949978);
    CHECK_EQ(v.points[0].utc_upper.value, 2049978);
    CHECK(v.recording_origin.lower_utc.valid);
    const auto offset = s.bytes.size();
    pcr(918001, true);
    s.pes(920000);
    pcr(927001);
    CHECK_EQ(
        kirino_analysis_feed(a.get(), s.bytes.data() + offset, s.bytes.size() - offset, offset),
        KIRINO_OK);
    c = snapshot_clock(a.get());
    const auto &after = *kirino_clock_snapshot_view(c.get());
    CHECK_EQ(after.interval_count, 2u);
    CHECK_EQ(after.points[after.point_count - 1].reason, KIRINO_PROJECTION_NO_UTC);
    CHECK(!after.points[after.point_count - 1].utc_lower.valid);
  }
}

static void full_pcr_extension_keeps_clock_evidence() {
  for (auto [extension, expected_begin] :
       {std::pair{300u, int64_t{10000011}}, std::pair{511u, int64_t{10000019}}}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000, extension);
    s.pes(904500);
    s.utc();
    s.pcr(909000, extension);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(c.get());
    CHECK_EQ(v.interval_count, 1u);
    CHECK_EQ(v.point_count, 1u);
    CHECK_EQ(v.anchor_count, 1u);
    CHECK_EQ(v.intervals[0].value.ts.begin.value, expected_begin);
    CHECK_EQ(v.intervals[0].value.ts.end.value, expected_begin + 100000);
    CHECK_EQ(v.points[0].state, KIRINO_PROJECTION_KNOWN);
  }
}

static void independent_pts_survives_unusable_dts() {
  for (bool missing_dts : {false, true}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000);
    auto offset = s.pes(904500);
    auto *header = s.bytes.data() + offset + 4;
    header[7] = 0xc0;
    header[9] = (header[9] & 0x0f) | 0x30;
    if (!missing_dts) {
      header[5] = 14;
      header[8] = 10;
      std::copy_n(header + 9, 5, header + 14);
      header[14] = (header[14] & 0x0f) | 0x10;
      header[16] &= 0xfe;
      header[19] = 0xaa;
    }
    s.utc();
    s.pcr(909000);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(c.get());
    CHECK_EQ(v.point_count, 1u);
    CHECK_EQ(v.points[0].state, KIRINO_PROJECTION_KNOWN);
    CHECK_EQ(v.points[0].physical_offset, offset);
    CHECK_EQ(v.points[0].stamp.evidence->ts().pts_offset, offset + 13);
    CHECK_EQ(v.points[0].utc_lower.value, 950000);
    CHECK_EQ(v.points[0].utc_upper.value, 2050000);
  }
}

static void pts_prefixes_match_tolerant_pes_parsing() {
  for (auto [flags, prefix] : {std::pair{0x80, 0x10}, std::pair{0x80, 0x30}, std::pair{0xc0, 0x10},
                               std::pair{0xc0, 0x20}}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000);
    auto offset = s.pes(904500);
    auto *header = s.bytes.data() + offset + 4;
    header[7] = uint8_t(flags);
    header[9] = uint8_t((header[9] & 0x0f) | prefix);
    if (flags == 0xc0) {
      header[5] = 14;
      header[8] = 10;
      std::copy_n(header + 9, 5, header + 14);
      header[14] = (header[14] & 0x0f) | 0x10;
      header[19] = 0xaa;
    }
    s.pcr(909000);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(c.get());
    CHECK_EQ(v.point_count, 1u);
    CHECK_EQ(v.points[0].physical_offset, offset);
    CHECK_EQ(v.points[0].stamp.evidence->ts().pts_offset, offset + 13);
  }
}

static void invalid_pts_markers_do_not_create_clock_evidence() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500, 0x101, true);
  s.pcr(909000);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  const auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(v.interval_count, 1u);
  CHECK_EQ(v.point_count, 0u);
}

static void repeated_cc_compares_payload_and_preserves_real_clock_gaps() {
  for (bool changed : {false, true}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000);
    const auto first = s.pes(904500);
    if (changed) {
      const auto next = s.pes(906000);
      s.bytes[next + 3] = s.bytes[first + 3];
      s.cc[0x101] = 1;
    } else {
      Bytes repeated(s.bytes.begin() + first, s.bytes.begin() + first + 188);
      s.bytes.insert(s.bytes.end(), repeated.begin(), repeated.end());
    }
    s.pcr(909000);
    s.pes(913500);
    s.pcr(918000);
    feed(a.get(), s);
    auto snap = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(snap.get());
    CHECK_EQ(v.point_count, 2u);
    CHECK_EQ(v.interval_count, changed ? 2u : 1u);
    CHECK_EQ(v.points[0].physical_offset, first);
    CHECK_EQ(v.points[0].interval_id == v.points[1].interval_id, !changed);
    if (changed) {
      CHECK(!v.recording_origin.lower_utc.valid);
      CHECK_EQ(v.points[1].reason, KIRINO_PROJECTION_NO_UTC);
    }
  }
}

static void payload_continuity_is_checked_before_a_packet_pcr_anchors_utc() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  auto combined = [&](uint64_t pcr, uint64_t pts) {
    Stream packet_source;
    packet_source.pcr(pcr);
    packet_source.pes(pts);
    Bytes packet(packet_source.bytes.begin(), packet_source.bytes.begin() + 188);
    packet[1] |= 0x40;
    packet[3] = 0x30;
    packet[4] = 7;
    std::copy_n(packet_source.bytes.begin() + 192, 15, packet.begin() + 12);
    const auto offset = s.bytes.size();
    s.bytes.insert(s.bytes.end(), packet.begin(), packet.end());
    return offset;
  };
  const auto first = combined(900900, 904500);
  s.utc();
  const auto gap = combined(909000, 913500);
  feed(a.get(), s);
  auto snap = snapshot_clock(a.get());
  const auto &v = *kirino_clock_snapshot_view(snap.get());
  CHECK_EQ(v.interval_count, 2u);
  CHECK_EQ(v.anchor_count, 0u);
  CHECK_EQ(v.intervals[0].value.ts.last_pcr_offset, first + 6);
  CHECK_EQ(v.intervals[1].value.ts.first_pcr_offset, gap + 6);
  CHECK_EQ(v.point_count, 2u);
  CHECK(!v.points[0].utc_lower.valid);
  CHECK(!v.points[1].utc_lower.valid);
  CHECK(v.points[0].interval_id != v.points[1].interval_id);
}

static void pre_service_payload_gaps_cannot_certify_recording_head_utc() {
  for (bool changed : {false, true}) {
    auto a = analysis_clock();
    Stream s;
    auto combined = [&](uint64_t pcr, uint64_t pts) {
      Stream source;
      source.pcr(pcr);
      source.pes(pts);
      Bytes packet(source.bytes.begin(), source.bytes.begin() + 188);
      packet[1] |= 0x40;
      packet[3] = 0x30;
      packet[4] = 7;
      std::copy_n(source.bytes.begin() + 192, 15, packet.begin() + 12);
      s.bytes.insert(s.bytes.end(), packet.begin(), packet.end());
    };
    combined(900000, 904500);
    combined(changed ? 909000 : 900000, changed ? 913500 : 904500);
    s.headers();
    s.cc[0x101] = 1;
    s.pes(918000);
    s.pes(919500, 0x102);
    s.utc();
    s.pcr(927000);
    feed(a.get(), s);
    KirinoRecordingOriginView origin{};
    CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &origin), KIRINO_OK);
    CHECK_EQ(bool(origin.head_coverage), !changed);
    CHECK_EQ(origin.media_origin.valid, !changed);
    CHECK_EQ(origin.estimated_utc.valid, !changed);
    CHECK_EQ(origin.lower_utc.valid, !changed);
  }
}

static void duplicate_pid_keeps_the_first_track_clock() {
  auto a = analysis_clock();
  Stream s;
  s.add(0, pat());
  s.add(0x100, section(2, 100, 0, 0, 1, {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0}));
  s.add(0x100, section(2, 100, 0, 1, 1,
                       {0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  s.add(0x11, sdt());
  s.pcr(900000);
  s.pes(904500);
  s.pcr(909000);
  feed(a.get(), s);
  auto si = snapshot(a.get());
  CHECK_EQ(view(si).service_count, 1u);
  const auto &service = view(si).services[0];
  CHECK_EQ(service.component_count, 2u);
  CHECK_EQ(service.components[0].transport.value.ts.pid, 0x101u);
  CHECK_EQ(service.components[0].transport.value.ts.stream_type, 0x1bu);
  CHECK(service.components[0].id.value);
  auto clock = snapshot_clock(a.get());
  const auto &v = *kirino_clock_snapshot_view(clock.get());
  CHECK_EQ(v.point_count, 1u);
  CHECK_EQ(v.points[0].track.value, service.components[0].id.value);
  CHECK_EQ(v.points[0].track.source.value, service.components[0].id.source.value);
  CHECK_EQ(v.intervals[0].value.ts.begin.value, 10000000);
  CHECK_EQ(v.intervals[0].value.ts.end.value, 10100000);
}

static void no_anchor_or_extrapolation() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(1000000);
  s.pcr(909000);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  CHECK_EQ(kirino_clock_snapshot_view(c.get())->points[0].state, KIRINO_PROJECTION_UNKNOWN);
  auto offset = s.bytes.size();
  Stream next;
  next.cc = s.cc;
  next.utc();
  next.pcr(918000);
  feed(a.get(), next, offset);
  c = snapshot_clock(a.get());
  auto &p = kirino_clock_snapshot_view(c.get())->points[0];
  CHECK_EQ(p.state, KIRINO_PROJECTION_UNKNOWN);
  CHECK(!p.utc_lower.valid);
}

static void wrap_and_discontinuity() {
  const auto mod = uint64_t(1) << 33;
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(mod - 4500);
  s.pes(mod - 2250);
  s.utc();
  s.pcr(4500);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  CHECK(kirino_clock_snapshot_view(c.get())->points[0].utc_lower.valid);
  auto before = kirino_clock_snapshot_view(c.get())->interval_count;
  Stream next;
  next.cc = s.cc;
  next.pcr(9000, 0, true);
  next.pes(10000);
  next.pcr(18000);
  feed(a.get(), next, s.bytes.size());
  c = snapshot_clock(a.get());
  auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_GT(v.interval_count, before);
  CHECK(!v.points[v.point_count - 1].utc_lower.valid);
}

static void split_pes_retains_the_actual_pts_field_position() {
  for (uint8_t size : {5, 255}) {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000);
    auto positions = s.split_pes(904500, 8, false, size);
    s.utc();
    s.pcr(909000);
    feed(a.get(), s);
    auto clock = snapshot_clock(a.get());
    auto &view = *kirino_clock_snapshot_view(clock.get());
    CHECK_EQ(view.point_count, 1u);
    CHECK_EQ(view.points[0].physical_offset, positions.first);
    CHECK_EQ(view.points[0].stamp.evidence->ts().pts_offset, positions.second);
  }
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.split_pes(904500, 8, true);
  s.utc();
  s.pcr(909000);
  s.pes(905000, 0x101, true);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  CHECK_EQ(kirino_clock_snapshot_view(c.get())->point_count, 0u);
}

static void removed_program_cannot_stamp_new_packets() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  Stream next;
  next.cc = s.cc;
  next.add(0, section(0, 42, 1, 0, 0, {}));
  next.pcr(918000);
  next.pes(919000);
  next.utc(2);
  next.pcr(927000);
  feed(a.get(), next, s.bytes.size());
  auto c = snapshot_clock(a.get());
  CHECK_EQ(kirino_clock_snapshot_view(c.get())->point_count, 1u);
}

static void multi_packet_utc_uses_its_true_pcr_neighbors() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(902250);
  Bytes time{0x73, 0x70, 213, 0x9e, 0x8b, 9, 0, 1, 0xf0, 202, 0xfe, 200};
  time.resize(212, 0);
  checksum(time);
  auto first = packet(0x14, s.cc[0x14]++, true, std::span(time).first(183));
  s.bytes.insert(s.bytes.end(), first.begin(), first.end());
  auto middle = s.pcr(904500);
  auto rest = packet(0x14, s.cc[0x14]++, false, std::span(time).subspan(183));
  s.bytes.insert(s.bytes.end(), rest.begin(), rest.end());
  s.pcr(909000);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(v.anchor_count, 1u);
  CHECK_EQ(v.anchors[0].value.ts.after_pcr_offset, middle + 6);
  CHECK_EQ(v.points[0].utc_lower.value, 975000);
  CHECK_EQ(v.points[0].utc_upper.value, 2025000);
}

static void changed_pcr_and_conflicting_utc_are_not_connected() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(904500);
  s.utc();
  s.pcr(909000);
  s.utc(0x30);
  s.pcr(918000);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  CHECK_EQ(kirino_clock_snapshot_view(c.get())->points[0].state, KIRINO_PROJECTION_AMBIGUOUS);
  auto other = analysis_clock();
  Stream t;
  t.headers();
  t.pcr(900000);
  t.pes(904500);
  t.utc();
  t.pcr(909000);
  t.add(0x100, section(2, 100, 1, 0, 0, {0xe1, 2, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0}));
  t.pcr(9000, 0, false, 0x102);
  t.pes(10000);
  t.pcr(18000, 0, false, 0x102);
  feed(other.get(), t);
  c = snapshot_clock(other.get());
  auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(v.interval_count, 2u);
  CHECK(!v.points[v.point_count - 1].utc_lower.valid);
}

static void audio_component_changes_preserve_clock_and_recording_origin() {
  auto a = analysis_clock();
  Stream s;
  auto pmt = [&](unsigned version, bool extra) {
    Bytes body{0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0};
    if (extra)
      body.insert(body.end(), {0x0f, 0xe1, 3, 0xf0, 0});
    s.add(0x100, section(2, 100, version, 0, 0, body));
  };
  s.add(0, pat());
  pmt(0, true);
  s.add(0x11, sdt());
  s.program();
  s.pcr(900000);
  s.pes(904500);
  s.pes(904500, 0x102);
  s.pes(904500, 0x103);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto before = snapshot_clock(a.get());
  const auto &original = *kirino_clock_snapshot_view(before.get());
  CHECK(original.recording_origin.estimated_utc.valid);
  CHECK_EQ(original.point_count, 3u);
  for (uint64_t version : {1, 2}) {
    auto offset = s.bytes.size();
    pmt(version, version == 2);
    s.pcr(909000 + version * 9000);
    s.pes(913500 + version * 9000);
    s.utc();
    s.pcr(918000 + version * 9000);
    CHECK_EQ(
        kirino_analysis_feed(a.get(), s.bytes.data() + offset, s.bytes.size() - offset, offset),
        KIRINO_OK);
    auto after = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(after.get());
    CHECK_EQ(v.interval_count, 1u);
    CHECK_EQ(v.point_count, version + 3u);
    const auto &point = v.points[v.point_count - 1];
    CHECK_EQ(point.interval_id, original.points[0].interval_id);
    CHECK_EQ(point.state, KIRINO_PROJECTION_KNOWN);
    CHECK(point.utc_lower.valid);
    CHECK(v.recording_origin.estimated_utc.valid);
    CHECK_EQ(v.recording_origin.estimated_utc.value, original.recording_origin.estimated_utc.value);
  }
}

static void established_recording_head_accepts_late_utc_after_component_removal() {
  auto a = analysis_clock();
  Stream s;
  s.add(0, pat());
  s.add(0x100, section(2, 100, 0, 0, 0,
                       {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  s.pcr(900000);
  s.pes(904500);
  s.pes(895500, 0x102);
  s.pcr(909000);
  feed(a.get(), s);
  auto before = snapshot_clock(a.get());
  const auto &head = kirino_clock_snapshot_view(before.get())->recording_origin;
  CHECK(head.media_origin.valid);
  CHECK(!head.estimated_utc.valid);
  auto offset = s.bytes.size();
  s.add(0x100, section(2, 100, 1, 0, 0, {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0}));
  s.pcr(918000);
  s.pes(922500);
  s.utc();
  s.pcr(927000);
  CHECK_EQ(kirino_analysis_feed(a.get(), s.bytes.data() + offset, s.bytes.size() - offset, offset),
           KIRINO_OK);
  auto after = snapshot_clock(a.get());
  const auto &v = *kirino_clock_snapshot_view(after.get());
  CHECK_EQ(v.interval_count, 1u);
  CHECK(v.recording_origin.estimated_utc.valid);
  CHECK(v.recording_origin.lower_utc.valid);
  CHECK_EQ(v.recording_origin.media_origin.value, head.media_origin.value);
}

static void incomplete_recording_head_cannot_mix_component_rosters() {
  auto a = analysis_clock();
  Stream s;
  s.add(0, pat());
  s.add(0x100, section(2, 100, 0, 0, 0,
                       {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0, 0x0f,
                        0xe1, 3, 0xf0, 0}));
  s.pcr(900000);
  s.pes(904500);
  s.pes(895500, 0x102);
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto before = snapshot_clock(a.get());
  CHECK(!kirino_clock_snapshot_view(before.get())->recording_origin.estimated_utc.valid);
  auto offset = s.bytes.size();
  s.add(0x100, section(2, 100, 1, 0, 0,
                       {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 3, 0xf0, 0}));
  s.pcr(918000);
  CHECK_EQ(kirino_analysis_feed(a.get(), s.bytes.data() + offset, s.bytes.size() - offset, offset),
           KIRINO_OK);
  auto after = snapshot_clock(a.get());
  CHECK(!kirino_clock_snapshot_view(after.get())->recording_origin.estimated_utc.valid);
  offset = s.bytes.size();
  s.pes(891000, 0x103);
  s.pes(922500);
  s.utc();
  s.pcr(927000);
  CHECK_EQ(kirino_analysis_feed(a.get(), s.bytes.data() + offset, s.bytes.size() - offset, offset),
           KIRINO_OK);
  after = snapshot_clock(a.get());
  const auto &v = *kirino_clock_snapshot_view(after.get());
  CHECK(!v.recording_origin.estimated_utc.valid);
  CHECK(!v.recording_origin.media_origin.valid);
  CHECK_EQ(v.interval_count, 1u);
  CHECK_EQ(v.points[v.point_count - 1].state, KIRINO_PROJECTION_KNOWN);
}

static void changed_media_identity_does_not_reuse_utc() {
  for (bool replace_all : {false, true}) {
    auto a = analysis_clock();
    Stream s;
    s.add(0, pat());
    s.add(0x100, section(2, 100, 0, 0, 0,
                         {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
    s.pcr(900000);
    s.pes(904500);
    s.pes(904500, 0x102);
    s.utc();
    s.pcr(909000);
    feed(a.get(), s);
    auto before = snapshot_clock(a.get());
    CHECK_EQ(kirino_clock_snapshot_view(before.get())->points[0].state, KIRINO_PROJECTION_KNOWN);
    auto offset = s.bytes.size();
    s.add(0x100, section(2, 100, 1, 0, 0,
                         {0xe1, 1, 0xf0, 0, uint8_t(replace_all ? 0x1b : 0x02), 0xe1,
                          uint8_t(replace_all ? 3 : 1), 0xf0, 0, 0x0f, 0xe1,
                          uint8_t(replace_all ? 4 : 2), 0xf0, 0}));
    s.pcr(918000);
    s.pes(922500, replace_all ? 0x103 : 0x101);
    s.pcr(927000);
    CHECK_EQ(
        kirino_analysis_feed(a.get(), s.bytes.data() + offset, s.bytes.size() - offset, offset),
        KIRINO_OK);
    auto after = snapshot_clock(a.get());
    const auto &v = *kirino_clock_snapshot_view(after.get());
    CHECK_EQ(v.interval_count, 2u);
    CHECK_EQ(v.point_count, 3u);
    CHECK(v.points[2].interval_id != v.points[0].interval_id);
    CHECK(!v.points[2].utc_lower.valid);
  }
}

static void unchanged_si_and_queries_do_no_reconstruction() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.program();
  s.pcr(900000);
  s.pes(900000);
  s.utc();
  s.pcr(900000);
  feed(a.get(), s);
  auto si = snapshot(a.get());
  auto c = snapshot_clock(a.get());
  auto count = kirino::analysis::work_counts;
  KirinoAnalysisProgress before{}, after{};
  kirino_analysis_progress(a.get(), &before);
  for (int i = 0; i < 10000; ++i) {
    KirinoAcquisitionSummary q{};
    CHECK_EQ(kirino_analysis_query(a.get(), &q), KIRINO_OK);
    auto reuse = snapshot_clock(a.get());
    CHECK_EQ(reuse.get(), c.get());
  }
  kirino_analysis_progress(a.get(), &after);
  CHECK_EQ(after.retained_parsed_bytes, before.retained_parsed_bytes);
  CHECK_EQ(after.snapshot_bytes, before.snapshot_bytes);
  auto offset = s.bytes.size();
  auto counters = s.cc;
  for (int i = 0; i < 1000; ++i) {
    Stream next;
    next.cc = counters;
    next.pcr(900000);
    next.pes(900000);
    next.program();
    next.utc();
    next.pcr(900000);
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
    auto retained = snapshot(a.get());
  }
  const auto now = kirino::analysis::work_counts;
  CHECK_EQ(now.parse, count.parse);
  CHECK_EQ(now.text_decode, count.text_decode);
  CHECK_EQ(now.raw_copy, count.raw_copy);
  CHECK_EQ(now.collection_build, count.collection_build);
}

static void histories_and_shared_snapshot_storage_are_bounded() {
  KirinoAnalysisConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.observe_clock = true;
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.max_parsed_bytes = 16 * 1024 * 1024;
  config.max_snapshot_bytes = 32 * 1024 * 1024;
  auto a = analysis(&config);
  Stream s;
  s.headers();
  feed(a.get(), s);
  auto offset = s.bytes.size();
  auto counters = s.cc;
  Clock old(nullptr, kirino_clock_snapshot_release);
  for (int i = 0; i < 5000; ++i) {
    Stream next;
    next.cc = counters;
    next.pcr(900000);
    next.pes(900000);
    next.utc();
    next.pcr(900000);
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
    if (i == 0)
      old = snapshot_clock(a.get());
  }
  auto c = snapshot_clock(a.get());
  auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(v.point_count, 4096u);
  CHECK_EQ(v.anchor_count, 4096u);
  CHECK_LE(v.interval_count, 256u);
  auto si = snapshot(a.get());
  const auto &point = kirino_clock_snapshot_view(old.get())->points[0];
  KirinoProgramProjection *projection = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), c.get(), point.service, point.stamp, &projection),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(projection)->state, KIRINO_PROJECTION_STALE);
  CHECK_EQ(kirino_program_projection_view(projection)->reason, KIRINO_PROJECTION_EVICTED);
  kirino_program_projection_release(projection);
  KirinoAnalysisProgress p{};
  kirino_analysis_progress(a.get(), &p);
  CHECK_LE(p.retained_parsed_bytes, config.max_parsed_bytes);
  CHECK_LE(p.snapshot_bytes, config.max_snapshot_bytes);
}

static void continuous_si_publication_survives_clock_history_pressure() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.observe_clock = true;
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  auto a = analysis(&config);
  Stream initial;
  initial.headers();
  initial.add(0x12, eit());
  initial.add(0x12, eit(1));
  feed(a.get(), initial);
  auto offset = initial.bytes.size();
  auto counters = initial.cc;
  auto original = snapshot(a.get());
  Snapshot current(nullptr, kirino_si_snapshot_release);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> clock(
      nullptr, kirino_clock_publication_release);
  std::shared_ptr<const KirinoClockEvidence> original_point;
  for (uint64_t i = 0; i < 8000; ++i) {
    Stream next;
    next.cc = counters;
    next.pcr(900000 + i * 3000);
    const auto packet_offset = offset + next.pes(900000 + i * 3000);
    next.pcr(903000 + i * 3000);
    if (i % 30 == 0) {
      next.utc();
      next.add(0x12, eit(0, (i / 30) & 31));
      next.add(0x12, eit(1, (i / 30) & 31));
    }
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
    if (i % 10 != 0)
      continue;
    auto point = a->ts()->clocks->packet_evidence(packet_offset, 0x101, 900000 + i * 3000);
    CHECK(point);
    if (!original_point)
      original_point = point;
    KirinoSISnapshot *si = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &si), KIRINO_OK);
    current.reset(si);
    KirinoClockPublication *publication = nullptr;
    CHECK_EQ(kirino_analysis_clock_publication(a.get(), &publication), KIRINO_OK);
    clock.reset(publication);
    CHECK_EQ(a->ts()->clocks->packet_evidence(packet_offset, 0x101, 900000 + i * 3000), point);
    CHECK_EQ(original_point->ts().raw_pts, 900000u);
    CHECK_EQ(clock->last_serial, point->retained_serial);
    CHECK_EQ(view(current).service_count, 1u);
    CHECK_GT(view(current).event_count, 0u);
    CHECK_EQ(view(original).events[0].event_id, 1000);
    KirinoAnalysisProgress usage{};
    CHECK_EQ(kirino_analysis_progress(a.get(), &usage), KIRINO_OK);
    CHECK_LE(usage.retained_parsed_bytes, 4u * 1024 * 1024);
  }
}

static void snapshot_slot_limit_preserves_clock_history() {
  for (auto mode : {KIRINO_ANALYSIS_FINITE, KIRINO_ANALYSIS_CONTINUOUS}) {
    KirinoAnalysisConfig config{};
    config.mode = mode;
    config.observe_clock = true;
    config.max_snapshots = 1;
    auto a = analysis(&config);
    Stream stream;
    stream.headers();
    stream.pcr(900000);
    const auto first = stream.pes(900000);
    stream.pcr(903000);
    stream.pes(903000);
    feed(a.get(), stream);
    auto retained = snapshot(a.get());
    auto point = a->ts()->clocks->packet_evidence(first, 0x101, 900000);
    CHECK(point);
    const auto revision = a->ts()->clocks->current_revision();
    KirinoSISnapshot *excess = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &excess), KIRINO_LIMIT);
    CHECK(!excess);
    CHECK_EQ(a->ts()->clocks->current_revision(), revision);
    CHECK_EQ(a->ts()->clocks->packet_evidence(first, 0x101, 900000), point);
    retained.reset();
    auto replacement = snapshot(a.get());
    CHECK_EQ(view(replacement).service_count, 1u);
  }
}

static void continuous_clock_snapshot_survives_history_pressure() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.observe_clock = true;
  auto a = analysis(&config);
  Stream initial;
  initial.headers();
  feed(a.get(), initial);
  auto offset = initial.bytes.size();
  auto counters = initial.cc;
  Clock original(nullptr, kirino_clock_snapshot_release);
  Clock current(nullptr, kirino_clock_snapshot_release);
  for (uint64_t i = 0; i < 8000; ++i) {
    Stream next;
    next.cc = counters;
    next.pcr(900000 + i * 3000);
    const auto packet_offset = offset + next.pes(900000 + i * 3000);
    next.pcr(903000 + i * 3000);
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
    if (i % 10 != 0)
      continue;
    auto point = a->ts()->clocks->packet_evidence(packet_offset, 0x101, 900000 + i * 3000);
    CHECK(point);
    auto replacement = snapshot_clock(a.get());
    const auto &view = *kirino_clock_snapshot_view(replacement.get());
    CHECK_GT(view.point_count, 0u);
    CHECK_EQ(view.points[view.point_count - 1].stamp.evidence, point.get());
    if (!original)
      original = std::move(replacement);
    else
      current = std::move(replacement);
    const auto &old = *kirino_clock_snapshot_view(original.get());
    CHECK_EQ(old.point_count, 1u);
    CHECK_EQ(old.points[0].stamp.evidence->ts().raw_pts, 900000u);
    KirinoAnalysisProgress usage{};
    CHECK_EQ(kirino_analysis_progress(a.get(), &usage), KIRINO_OK);
    CHECK_LE(usage.retained_parsed_bytes, 4u * 1024 * 1024);
  }
}

static void clock_snapshot_slot_limit_preserves_history() {
  for (auto mode : {KIRINO_ANALYSIS_FINITE, KIRINO_ANALYSIS_CONTINUOUS}) {
    KirinoAnalysisConfig config{};
    config.mode = mode;
    config.observe_clock = true;
    config.max_snapshots = 1;
    auto a = analysis(&config);
    Stream stream;
    stream.headers();
    stream.pcr(900000);
    const auto first = stream.pes(900000);
    stream.pcr(903000);
    feed(a.get(), stream);
    auto retained = snapshot_clock(a.get());
    Stream next;
    next.cc = stream.cc;
    next.pes(903000);
    next.pcr(906000);
    feed(a.get(), next, stream.bytes.size());
    auto point = a->ts()->clocks->packet_evidence(first, 0x101, 900000);
    CHECK(point);
    const auto revision = a->ts()->clocks->current_revision();
    KirinoClockSnapshot *excess = nullptr;
    CHECK_EQ(kirino_analysis_clock_snapshot(a.get(), &excess), KIRINO_LIMIT);
    CHECK(!excess);
    CHECK_EQ(a->ts()->clocks->current_revision(), revision);
    CHECK_EQ(a->ts()->clocks->packet_evidence(first, 0x101, 900000), point);
    retained.reset();
    auto replacement = snapshot_clock(a.get());
    CHECK_EQ(kirino_clock_snapshot_view(replacement.get())->point_count, 2u);
  }
}

static void finite_clock_snapshot_pressure_does_not_discard_history() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_FINITE;
  config.observe_clock = true;
  auto a = analysis(&config);
  Stream initial;
  initial.headers();
  feed(a.get(), initial);
  auto offset = initial.bytes.size();
  auto counters = initial.cc;
  Clock current(nullptr, kirino_clock_snapshot_release);
  for (uint64_t i = 0; i < 8000; ++i) {
    Stream next;
    next.cc = counters;
    next.pcr(900000 + i * 3000);
    const auto packet_offset = offset + next.pes(900000 + i * 3000);
    next.pcr(903000 + i * 3000);
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
    if (i % 10 != 0)
      continue;
    const auto revision = a->ts()->clocks->current_revision();
    auto point = a->ts()->clocks->packet_evidence(packet_offset, 0x101, 900000 + i * 3000);
    CHECK(point);
    KirinoClockSnapshot *replacement = nullptr;
    const auto status = kirino_analysis_clock_snapshot(a.get(), &replacement);
    if (status == KIRINO_LIMIT) {
      CHECK(!replacement);
      CHECK_EQ(a->ts()->clocks->current_revision(), revision);
      CHECK_EQ(a->ts()->clocks->packet_evidence(packet_offset, 0x101, 900000 + i * 3000), point);
      CHECK_EQ(kirino_clock_snapshot_view(current.get())->point_count, i - 9);
      return;
    }
    CHECK_EQ(status, KIRINO_OK);
    current.reset(replacement);
  }
  CHECK(false);
}

static void evicted_utc_evidence_cannot_keep_an_old_point_known() {
  KirinoAnalysisConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.observe_clock = true;
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.max_parsed_bytes = 16 * 1024 * 1024;
  config.max_snapshot_bytes = 32 * 1024 * 1024;
  auto a = analysis(&config);
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(900000);
  s.utc();
  s.pcr(900000);
  feed(a.get(), s);
  auto old = snapshot_clock(a.get());
  auto offset = s.bytes.size();
  auto counters = s.cc;
  for (int i = 0; i < 4097; ++i) {
    Stream next;
    next.cc = counters;
    next.pcr(900000, 0, i == 0);
    next.utc();
    next.pcr(900000);
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
  }
  auto c = snapshot_clock(a.get());
  auto &v = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(v.point_count, 1u);
  CHECK_EQ(v.points[0].state, KIRINO_PROJECTION_STALE);
  CHECK_EQ(kirino_clock_snapshot_view(old.get())->points[0].state, KIRINO_PROJECTION_KNOWN);
}

static void exact_half_wrap_pts_has_no_unique_clock_domain() {
  auto a = analysis_clock();
  Stream s;
  s.headers();
  s.pcr(900000);
  s.pes(900000 + (uint64_t(1) << 32));
  s.utc();
  s.pcr(909000);
  feed(a.get(), s);
  auto c = snapshot_clock(a.get());
  CHECK_EQ(kirino_clock_snapshot_view(c.get())->point_count, 0u);
}

static void interval_and_pf_caps_preserve_owned_old_values() {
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
  auto old_si = snapshot(a.get());
  auto offset = s.bytes.size();
  auto counters = s.cc;
  for (int i = 1; i <= 300; ++i) {
    Stream next;
    next.cc = counters;
    next.program(uint8_t(i & 31));
    next.pcr(900000, 0, true);
    next.pes(904500);
    next.utc();
    next.pcr(909000);
    feed(a.get(), next, offset);
    offset += next.bytes.size();
    counters = next.cc;
  }
  auto c = snapshot_clock(a.get());
  auto si = snapshot(a.get());
  const auto &view = *kirino_clock_snapshot_view(c.get());
  CHECK_EQ(view.interval_count, 256u);
  CHECK_EQ(si->pf_history->publications.size(), 256u);
  CHECK_LE(view.point_count, 256u);
  auto &point = kirino_clock_snapshot_view(old.get())->points[0];
  KirinoProgramProjection *p = nullptr;
  CHECK_EQ(kirino_program_project(si.get(), c.get(), point.service, point.stamp, &p), KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(p)->state, KIRINO_PROJECTION_STALE);
  kirino_program_projection_release(p);
  CHECK_EQ(kirino_program_project(old_si.get(), old.get(), point.service, point.stamp, &p),
           KIRINO_OK);
  CHECK_EQ(kirino_program_projection_view(p)->state, KIRINO_PROJECTION_KNOWN);
  kirino_program_projection_release(p);
}

static void resource_start_utc_needs_an_observed_origin_clock() {
  {
    auto a = analysis_clock();
    Stream s;
    s.headers();
    s.pcr(900000);
    s.pes(904500);
    s.utc();
    s.pcr(909000);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    CHECK(kirino_clock_snapshot_view(c.get())->origin_observed);
    CHECK(kirino_clock_snapshot_view(c.get())->recording_origin.lower_utc.valid);
  }
  {
    auto a = analysis_clock();
    Stream s;
    s.pcr(900000);
    s.headers();
    s.pcr(900000);
    s.pes(904500);
    s.utc();
    s.pcr(909000);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    auto &v = *kirino_clock_snapshot_view(c.get());
    CHECK(v.recording_origin.lower_utc.valid);
    CHECK_EQ(v.recording_origin.lower_utc.value, 950000);
    CHECK_EQ(v.recording_origin.upper_utc.value, 2050000);
    KirinoClockPublication *publication = nullptr;
    CHECK_EQ(kirino_analysis_clock_publication(a.get(), &publication), KIRINO_OK);
    const auto *start = kirino_clock_publication_recording_origin(publication);
    CHECK(start->estimated_utc.valid);
    CHECK_EQ(start->lower_utc.value, v.recording_origin.lower_utc.value);
    CHECK_EQ(start->upper_utc.value, v.recording_origin.upper_utc.value);
    kirino_clock_publication_release(publication);
    CHECK_EQ(v.intervals[0].value.ts.first_pcr_offset, 6u);
  }
  {
    auto a = analysis_clock();
    Stream s;
    s.pcr(900000);
    s.pcr(9000, 0, true);
    s.headers();
    s.pcr(9000);
    s.pes(10000);
    s.utc();
    s.pcr(18000);
    feed(a.get(), s);
    auto c = snapshot_clock(a.get());
    CHECK(!kirino_clock_snapshot_view(c.get())->recording_origin.lower_utc.valid);
  }
}

int main() {
  packet_observation_uses_bracketing_pcr();
  try {
    publication_preserves_retained_pcr_floor();
    bracketed_utc_has_bounds_and_physical_evidence();
    pcr_reserved_bits_do_not_discard_clock_evidence();
    full_pcr_extension_keeps_clock_evidence();
    independent_pts_survives_unusable_dts();
    pts_prefixes_match_tolerant_pes_parsing();
    invalid_pts_markers_do_not_create_clock_evidence();
    repeated_cc_compares_payload_and_preserves_real_clock_gaps();
    payload_continuity_is_checked_before_a_packet_pcr_anchors_utc();
    pre_service_payload_gaps_cannot_certify_recording_head_utc();
    duplicate_pid_keeps_the_first_track_clock();
    no_anchor_or_extrapolation();
    wrap_and_discontinuity();
    split_pes_retains_the_actual_pts_field_position();
    removed_program_cannot_stamp_new_packets();
    multi_packet_utc_uses_its_true_pcr_neighbors();
    changed_pcr_and_conflicting_utc_are_not_connected();
    audio_component_changes_preserve_clock_and_recording_origin();
    established_recording_head_accepts_late_utc_after_component_removal();
    incomplete_recording_head_cannot_mix_component_rosters();
    changed_media_identity_does_not_reuse_utc();
    unchanged_si_and_queries_do_no_reconstruction();
    histories_and_shared_snapshot_storage_are_bounded();
    continuous_si_publication_survives_clock_history_pressure();
    snapshot_slot_limit_preserves_clock_history();
    continuous_clock_snapshot_survives_history_pressure();
    clock_snapshot_slot_limit_preserves_history();
    finite_clock_snapshot_pressure_does_not_discard_history();
    evicted_utc_evidence_cannot_keep_an_old_point_known();
    exact_half_wrap_pts_has_no_unique_clock_domain();
    interval_and_pf_caps_preserve_owned_old_values();
    resource_start_utc_needs_an_observed_origin_clock();
    std::cout << "clock_map: 33/33 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
