// SPDX-License-Identifier: MPL-2.0
#include "dvr/transport_index.hpp"
#include "dvr_writer_fixture.hpp"
#include <iostream>
using namespace dvr_test;

namespace {
template <class Index>
KirinoRecordingOrigin *origin(Index *index, KirinoServiceID service, uint64_t epoch) {
  if constexpr (requires { index->recording_origin(service, epoch); })
    return index->recording_origin(service, epoch);
  else
    return nullptr;
}

void late_tot_establishes_reception_head_before_reader_bootstrap() {
  auto limits = write_limits();
  limits.max_past_bytes = 1 << 20;
  limits.max_future_bytes = 1 << 20;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  Stream s;
  for (unsigned n = 0; n < 7; ++n) {
    auto p = packet(0x1fff, 0xff);
    s.bytes.insert(s.bytes.end(), p.begin(), p.end());
  }
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.headers();
  s.pcr(180000);
  s.pes(180000, mpeg2());
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data(), s.bytes.size(), 0, nullptr), KIRINO_OK);
  KirinoDVRSnapshot *snap = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(d, &snap, nullptr), KIRINO_OK);
  auto view = kirino_dvr_snapshot_view(snap);
  CHECK_GT(view->range_count, 0u);
  auto pos = view->ranges[0].begin;
  auto pending = origin(d->ts_index(), pos.service, pos.timeline_epoch);
  CHECK(pending);
  CHECK(kirino_recording_origin_view(pending)->media_origin.valid);
  CHECK(!kirino_recording_origin_view(pending)->estimated_utc.valid);
  kirino_recording_origin_release(pending);
  auto before = s.bytes.size();
  s.utc(2);
  s.pcr(270000);
  s.pes(270000, mpeg2());
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data() + before, s.bytes.size() - before, before, nullptr),
           KIRINO_OK);
  auto established = origin(d->ts_index(), pos.service, pos.timeline_epoch);
  CHECK(established);
  auto v = kirino_recording_origin_view(established);
  CHECK(v->estimated_utc.valid);
  CHECK(v->head_coverage);
  CHECK_EQ(v->reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(v->media_origin.value, 1000000);
  CHECK_EQ(v->estimated_utc.value, 1000000);
  CHECK_EQ(v->source.value, kirino_source_identity_id(kirino_dvr_identity(d)).value);
  kirino_recording_origin_release(established);
  kirino_dvr_snapshot_release(snap);
  kirino_dvr_release(d);
}

KirinoDVRPosition first_position(KirinoDVR *d) {
  KirinoDVRSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(d, &snapshot, nullptr), KIRINO_OK);
  const auto *view = kirino_dvr_snapshot_view(snapshot);
  CHECK_GT(view->range_count, 0u);
  auto position = view->ranges[0].begin;
  kirino_dvr_snapshot_release(snapshot);
  return position;
}

KirinoDVR *make_dvr() {
  auto limits = write_limits();
  limits.max_past_bytes = 1 << 20;
  limits.max_future_bytes = 1 << 20;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  return d;
}

void feed(KirinoDVR *d, const Stream &s, size_t begin = 0) {
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data() + begin, s.bytes.size() - begin, begin, nullptr),
           KIRINO_OK);
}

void first_pes_before_pcr_and_wrap() {
  auto d = make_dvr();
  Stream s;
  constexpr uint64_t wrap = uint64_t(1) << 33;
  s.headers();
  s.pes(wrap - 90000, mpeg2());
  s.pcr(wrap - 45000);
  s.utc(1);
  s.pcr(45000);
  s.pes(45000, mpeg2());
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  auto v = kirino_recording_origin_view(value);
  CHECK(v->media_origin.valid);
  CHECK(v->estimated_utc.valid);
  int64_t expected = 0;
  CHECK(kirino::time::rescale_to_microseconds(int64_t(wrap - 90000), {1, 90000}, expected));
  CHECK_EQ(v->media_origin.value, expected);
  CHECK_EQ(v->estimated_utc.value, 500000);
  kirino_recording_origin_release(value);
  kirino_dvr_release(d);
}

void all_declared_av_including_unsupported_index_type() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  s.add(0x100, si_test::section(2, 100, 0, 0, 0,
                                {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 3, 0xe1, 2, 0xf0, 0}));
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  CHECK_EQ(origin(d->ts_index(), p.service, p.timeline_epoch), nullptr);
  auto begin = s.bytes.size();
  s.pes(45000, {0x55}, 0x102);
  s.utc(2);
  s.pcr(270000);
  s.pes(270000, mpeg2());
  feed(d, s, begin);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  auto v = kirino_recording_origin_view(value);
  CHECK(v->estimated_utc.valid);
  CHECK_EQ(v->media_origin.value, 500000);
  CHECK_EQ(v->estimated_utc.value, 500000);
  kirino_recording_origin_release(value);
  kirino_dvr_release(d);
}

void gap_degrades_old_epoch_without_seeding_new_epoch() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.utc(1);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto before = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(before);
  CHECK(kirino_recording_origin_view(before)->estimated_utc.valid);
  d->ts_index()->gap(s.bytes.size());
  auto old = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(old);
  auto v = kirino_recording_origin_view(old);
  CHECK(v->estimated_utc.valid);
  CHECK_EQ(v->precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  auto begin = s.bytes.size();
  s.headers();
  s.pcr(270000);
  s.pes(270000, mpeg2());
  s.pcr(360000);
  s.pes(360000, mpeg2());
  feed(d, s, begin);
  KirinoDVRSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(d, &snapshot, nullptr), KIRINO_OK);
  auto ranges = kirino_dvr_snapshot_view(snapshot);
  bool newer = false;
  for (size_t i = 0; i < ranges->range_count; ++i)
    if (ranges->ranges[i].begin.timeline_epoch != p.timeline_epoch) {
      newer = true;
      CHECK_EQ(origin(d->ts_index(), p.service, ranges->ranges[i].begin.timeline_epoch), nullptr);
    }
  CHECK(newer);
  kirino_dvr_snapshot_release(snapshot);
  kirino_recording_origin_release(before);
  kirino_recording_origin_release(old);
  kirino_dvr_release(d);
}

void pcr_reserved_bits_do_not_change_recording_origin() {
  KirinoRecordingOriginView reference{};
  for (uint8_t reserved : {uint8_t(0x7e), uint8_t(0), uint8_t(0x2a)}) {
    auto d = make_dvr();
    Stream s;
    s.headers();
    auto pcr = [&](uint64_t base) {
      auto at = s.pcr(base, 299);
      s.bytes[at + 10] = (s.bytes[at + 10] & 0x81) | reserved;
    };
    pcr(90001);
    s.pes(90001, mpeg2());
    pcr(180001);
    s.utc(2);
    pcr(270001);
    s.pes(270001, mpeg2());
    feed(d, s);
    auto p = first_position(d);
    auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
    CHECK(value);
    auto v = kirino_recording_origin_view(value);
    CHECK(v->head_coverage);
    CHECK(v->media_origin.valid);
    CHECK(v->estimated_utc.valid);
    if (reserved == 0x7e)
      reference = *v;
    else {
      CHECK_EQ(v->media_origin.value, reference.media_origin.value);
      CHECK_EQ(v->media_origin.timescale, reference.media_origin.timescale);
      CHECK_EQ(v->estimated_utc.value, reference.estimated_utc.value);
      CHECK_EQ(v->estimated_utc.timescale, reference.estimated_utc.timescale);
      CHECK_EQ(v->precision, reference.precision);
      CHECK_EQ(v->reliability, reference.reliability);
    }
    kirino_recording_origin_release(value);
    kirino_dvr_release(d);
  }
}

void pes_without_pts_waits_for_first_timestamped_component() {
  for (unsigned mode : {0u, 1u, 2u, 3u, 4u, 6u}) {
    auto d = make_dvr();
    Stream s;
    s.add(0, si_test::pat());
    s.add(0x100, si_test::section(2, 100, 0, 0, 0,
                                  {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 15, 0xe1, 2, 0xf0, 0}));
    s.pcr(90000);
    const unsigned extra = mode ? 7 : 0;
    Bytes header{
        0, 0, 1, 0xc0, 0, uint8_t(4 + extra), 0x80, uint8_t(mode == 3 ? 0x40 : 0), uint8_t(extra)};
    header.insert(header.end(), extra, 0xff);
    header.push_back(0xaa);
    if (mode == 4)
      header[5] = 3;
    auto append = [&](size_t begin, size_t count, bool start) {
      Bytes packet(188, 0xff);
      packet[0] = 0x47;
      packet[1] = uint8_t(start ? 0x41 : 1);
      packet[2] = 2;
      packet[3] = uint8_t(0x30 | (s.cc[0x102]++ & 15));
      packet[4] = uint8_t(183 - count);
      if (packet[4])
        packet[5] = 0;
      std::copy_n(header.begin() + begin, count, packet.begin() + 188 - count);
      s.bytes.insert(s.bytes.end(), packet.begin(), packet.end());
    };
    if (mode == 2 || mode == 6) {
      auto split = mode == 6 ? 12u : 8u;
      append(0, split, true);
      append(split, header.size() - split, false);
    } else
      append(0, header.size(), true);
    s.pes(90000, mpeg2());
    s.utc(1);
    s.pcr(180000);
    s.pes(180000, mpeg2());
    feed(d, s);
    auto p = first_position(d);
    CHECK_EQ(origin(d->ts_index(), p.service, p.timeline_epoch), nullptr);
    auto begin = s.bytes.size();
    s.pes(45000, {0x55}, 0x102);
    s.pcr(270000);
    s.pes(270000, mpeg2());
    feed(d, s, begin);
    auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
    if (mode == 3 || mode == 4)
      CHECK_EQ(value, nullptr);
    else {
      CHECK(value);
      auto v = kirino_recording_origin_view(value);
      CHECK(v->head_coverage);
      CHECK(v->media_origin.valid);
      CHECK(v->estimated_utc.valid);
      CHECK_EQ(v->media_origin.value, 500000);
      CHECK_EQ(v->estimated_utc.value, 500000);
      CHECK_EQ(v->reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
      kirino_recording_origin_release(value);
    }
    kirino_dvr_release(d);
  }
}

void malformed_pcr_and_bad_tot_do_not_establish_date() {
  for (unsigned bad_pcr : {0u, 1u, 2u, 3u}) {
    auto d = make_dvr();
    Stream s;
    s.headers();
    auto at = s.pcr(90000);
    if (bad_pcr == 1)
      s.bytes[at + 4] = 6;
    if (bad_pcr >= 2) {
      unsigned extension = bad_pcr == 2 ? 300 : 511;
      s.bytes[at + 10] |= 1;
      s.bytes[at + 11] = uint8_t(extension);
    }
    s.pes(90000, mpeg2());
    auto tot = si_test::tot();
    if (!bad_pcr)
      tot.back() ^= 1;
    s.add(0x14, tot);
    s.pcr(180000);
    s.pes(180000, mpeg2());
    feed(d, s);
    auto p = first_position(d);
    auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
    if (bad_pcr)
      CHECK_EQ(value, nullptr);
    else {
      CHECK(value);
      CHECK(!kirino_recording_origin_view(value)->estimated_utc.valid);
      kirino_recording_origin_release(value);
    }
    kirino_dvr_release(d);
  }
}

void optional_budget_is_reclaimed_before_critical_index_limit() {
  auto limits = write_limits();
  limits.max_past_bytes = 2 << 20;
  limits.max_future_bytes = 2 << 20;
  limits.max_total_bytes = 8 << 20;
  limits.max_index_bytes = 128 << 10;
  limits.max_index_entries = 4096;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.utc(1);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  kirino_recording_origin_release(value);
  bool reclaimed = false;
  for (uint64_t n = 3; n < 300 && !reclaimed; ++n) {
    auto begin = s.bytes.size();
    s.headers();
    s.pcr(n * 90000);
    s.pes(n * 90000, mpeg2());
    feed(d, s, begin);
    value = origin(d->ts_index(), p.service, p.timeline_epoch);
    reclaimed = value == nullptr;
    kirino_recording_origin_release(value);
  }
  CHECK(reclaimed);
  auto begin = s.bytes.size();
  s.headers();
  s.pcr(300 * 90000);
  s.pes(300 * 90000, mpeg2());
  feed(d, s, begin);
  CHECK_LE(d->index->resident_bytes(), limits.max_index_bytes);
  kirino_dvr_release(d);
}

void split_tot_uses_section_start_bracket() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  auto tot = si_test::tot();
  tot[7] = 1;
  tot.resize(tot.size() - 4);
  si_test::checksum(tot);
  auto part = [&](bool start, std::span<const uint8_t> bytes) {
    Bytes packet(188, 0xff);
    packet[0] = 0x47;
    packet[1] = start ? 0x40 : 0;
    packet[2] = 0x14;
    packet[3] = 0x30 | (s.cc[0x14]++ & 15);
    auto count = bytes.size() + (start ? 1 : 0);
    packet[4] = uint8_t(183 - count);
    packet[5] = 0;
    auto at = 188 - count;
    if (start)
      packet[at++] = 0;
    std::copy(bytes.begin(), bytes.end(), packet.begin() + at);
    s.bytes.insert(s.bytes.end(), packet.begin(), packet.end());
  };
  part(true, std::span<const uint8_t>(tot).first(8));
  s.pcr(180000);
  part(false, std::span<const uint8_t>(tot).subspan(8));
  s.pcr(270000);
  s.pes(270000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  auto v = kirino_recording_origin_view(value);
  CHECK(v->estimated_utc.valid);
  CHECK_EQ(v->estimated_utc.value, 1000000);
  kirino_recording_origin_release(value);
  kirino_dvr_release(d);
}

void clear_preserving_nonzero_reception_does_not_claim_head() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.utc(1);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s);
  CHECK_EQ(kirino_dvr_clear(d, true, nullptr), KIRINO_OK);
  auto begin = s.bytes.size();
  s.headers();
  s.pcr(270000);
  s.pes(270000, mpeg2());
  s.utc(3);
  s.pcr(360000);
  s.pes(360000, mpeg2());
  feed(d, s, begin);
  auto p = first_position(d);
  CHECK_EQ(origin(d->ts_index(), p.service, p.timeline_epoch), nullptr);
  kirino_dvr_release(d);
}

void pcr_only_pid_payload_gap_before_head_cannot_establish_origin() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  s.add(0x100, si_test::section(2, 100, 0, 0, 0, {0xe1, 3, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0}));
  s.pcr(90000, 0, false, 0x103);
  for (uint8_t cc : {0, 2}) {
    auto payload = packet(0x103, cc);
    s.bytes.insert(s.bytes.end(), payload.begin(), payload.end());
  }
  s.pes(90000, mpeg2());
  s.utc(1);
  s.pcr(180000, 0, false, 0x103);
  s.pes(180000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK_EQ(value, nullptr);
  kirino_dvr_release(d);
}

void pcr_payload_gap_cannot_resolve_pending_tot_before_rejection() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto before = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(before);
  CHECK(!kirino_recording_origin_view(before)->estimated_utc.valid);
  kirino_recording_origin_release(before);
  auto begin = s.bytes.size();
  s.utc(1);
  auto right = s.pcr(180000);
  s.bytes[right + 3] = 0x30 | 3;
  s.bytes[right + 4] = 7;
  feed(d, s, begin);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  CHECK(!kirino_recording_origin_view(value)->estimated_utc.valid);
  kirino_recording_origin_release(value);
  kirino_dvr_release(d);
}

void raw_packet_strides_keep_normalized_origin_coordinates() {
  KirinoRecordingOriginView baseline{};
  for (size_t stride : {188u, 192u, 204u}) {
    auto d = make_dvr();
    Stream s;
    s.headers();
    s.pcr(90000);
    s.pes(90000, mpeg2());
    s.pcr(180000);
    s.utc(2);
    s.pcr(270000);
    s.pes(270000, mpeg2());
    Bytes raw;
    for (size_t at = 0; at < s.bytes.size(); at += 188) {
      if (stride == 192)
        raw.insert(raw.end(), {0, 0, 0, uint8_t(at / 188)});
      raw.insert(raw.end(), s.bytes.begin() + at, s.bytes.begin() + at + 188);
      if (stride == 204)
        raw.insert(raw.end(), 16, 0);
    }
    CHECK_EQ(kirino_dvr_feed(d, raw.data(), raw.size(), 0, nullptr), KIRINO_OK);
    auto p = first_position(d);
    auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
    CHECK(value);
    auto v = kirino_recording_origin_view(value);
    CHECK(v->estimated_utc.valid);
    CHECK(v->head_coverage);
    CHECK_EQ(v->source.value, kirino_source_identity_id(kirino_dvr_identity(d)).value);
    CHECK_EQ(v->service.value, p.service.value);
    CHECK_EQ(v->transport.value.ts.service_id, 100);
    CHECK_EQ(v->transport.value.ts.transport_stream_id, 42);
    if (stride == 188)
      baseline = *v;
    else {
      CHECK_EQ(v->media_origin.value, baseline.media_origin.value);
      CHECK_EQ(v->estimated_utc.value, baseline.estimated_utc.value);
      CHECK_EQ(v->first_anchor_offset, baseline.first_anchor_offset);
      CHECK_EQ(p.ts.pes_offset, 3u * 188);
    }
    kirino_recording_origin_release(value);
    kirino_dvr_release(d);
  }
}

void services_keep_independent_pcr_domains_and_origins() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::section(0, 42, 0, 0, 0, {0, 100, 0xe1, 0, 0, 200, 0xe2, 0}));
  s.add(0x100, si_test::section(2, 100, 0, 0, 0, {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0}));
  s.add(0x200, si_test::section(2, 200, 0, 0, 0, {0xe2, 1, 0xf0, 0, 2, 0xe2, 1, 0xf0, 0}));
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.pcr(900000, 0, false, 0x201);
  s.pes(945000, mpeg2(), 0x201);
  s.pcr(180000);
  s.pcr(990000, 0, false, 0x201);
  s.utc(2);
  s.pcr(270000);
  s.pcr(1080000, 0, false, 0x201);
  feed(d, s);
  bool first = false, second = false;
  uint64_t first_service = 0, second_service = 0;
  for (const auto &point : d->ts_index()->points()) {
    auto p = d->ts_index()->position(point);
    auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
    CHECK(value);
    auto v = kirino_recording_origin_view(value);
    CHECK(v->estimated_utc.valid);
    CHECK(v->head_coverage);
    CHECK_EQ(v->service.value, p.service.value);
    if (point.ts_service_id == 100) {
      first = true;
      first_service = p.service.value;
      CHECK_EQ(v->media_origin.value, 1000000);
      CHECK_EQ(v->estimated_utc.value, 1000000);
    } else {
      CHECK_EQ(point.ts_service_id, 200);
      second = true;
      second_service = p.service.value;
      CHECK_EQ(v->media_origin.value, 10500000);
      CHECK_EQ(v->estimated_utc.value, 1500000);
    }
    kirino_recording_origin_release(value);
  }
  CHECK(first && second);
  CHECK(first_service != second_service);
  kirino_dvr_release(d);
}

void split_pes_header_requires_contiguous_payload() {
  for (bool gap : {false, true}) {
    auto d = make_dvr();
    Stream s;
    s.headers();
    s.pcr(90000);
    s.split_pes(90000, 8, gap);
    s.headers();
    s.utc(1);
    s.pcr(180000);
    s.pes(180000, mpeg2());
    feed(d, s);
    auto p = first_position(d);
    auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
    if (gap)
      CHECK_EQ(value, nullptr);
    else {
      CHECK(value);
      auto v = kirino_recording_origin_view(value);
      CHECK(v->estimated_utc.valid);
      CHECK(v->head_coverage);
      CHECK_EQ(v->media_origin.value, 1000000);
      kirino_recording_origin_release(value);
    }
    kirino_dvr_release(d);
  }
}

void compatible_pmt_keeps_head_but_pat_reappearance_does_not_reprove_it() {
  auto d = make_dvr();
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  s.utc(1);
  s.pcr(180000);
  s.pes(180000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  auto established = *kirino_recording_origin_view(value);
  CHECK(established.estimated_utc.valid);
  kirino_recording_origin_release(value);
  auto begin = s.bytes.size();
  s.headers(1);
  s.pcr(270000);
  s.pes(270000, mpeg2());
  feed(d, s, begin);
  value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  CHECK_EQ(kirino_recording_origin_view(value)->estimated_utc.value,
           established.estimated_utc.value);
  CHECK_EQ(kirino_recording_origin_view(value)->origin_identity, established.origin_identity);
  kirino_recording_origin_release(value);
  begin = s.bytes.size();
  s.add(0, si_test::section(0, 42, 1, 0, 0, {}));
  feed(d, s, begin);
  begin = s.bytes.size();
  s.add(0, si_test::pat(2));
  auto pmt = si_test::pmt();
  pmt[12] = 2;
  pmt.resize(pmt.size() - 4);
  si_test::checksum(pmt);
  s.add(0x100, pmt);
  s.pcr(360000);
  s.pes(360000, mpeg2());
  s.utc(4);
  s.pcr(450000);
  s.pes(450000, mpeg2());
  feed(d, s, begin);
  auto latest = d->ts_index()->position(d->ts_index()->points().back());
  CHECK(latest.timeline_epoch != p.timeline_epoch);
  CHECK_EQ(origin(d->ts_index(), latest.service, latest.timeline_epoch), nullptr);
  value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  CHECK_EQ(kirino_recording_origin_view(value)->estimated_utc.value,
           established.estimated_utc.value);
  CHECK_EQ(kirino_recording_origin_view(value)->precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  kirino_recording_origin_release(value);
  kirino_dvr_release(d);
}

void ambiguous_pts_and_reverse_pcr_cannot_finish_a_missing_component_head() {
  for (bool reverse : {false, true}) {
    auto d = make_dvr();
    Stream s;
    s.add(0, si_test::pat());
    s.add(0x100, si_test::section(2, 100, 0, 0, 0,
                                  {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 3, 0xe1, 2, 0xf0, 0}));
    s.pcr(90000);
    s.pes(90000, mpeg2());
    if (reverse) {
      s.pcr(45000);
      s.pes(45000, {0x55}, 0x102);
    } else
      s.pes(90000 + (uint64_t(1) << 32), {0x55}, 0x102);
    s.utc(1);
    s.pcr(180000);
    s.pes(180000, mpeg2());
    feed(d, s);
    auto p = first_position(d);
    CHECK_EQ(origin(d->ts_index(), p.service, p.timeline_epoch), nullptr);
    kirino_dvr_release(d);
  }
}

void late_component_after_thirteen_hours_keeps_initial_pts_cycle() {
  auto d = make_dvr();
  Stream s;
  s.add(0, si_test::pat());
  s.add(0x100, si_test::section(2, 100, 0, 0, 0,
                                {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 3, 0xe1, 2, 0xf0, 0}));
  s.pcr(90000);
  s.pes(90000, mpeg2());
  constexpr uint64_t late = 13ULL * 60 * 60 * 90000;
  s.pcr(late + 90000);
  s.pes(45000, {0x55}, 0x102);
  s.utc(2);
  s.pcr(late + 180000);
  s.pes(late + 180000, mpeg2());
  feed(d, s);
  auto p = first_position(d);
  auto value = origin(d->ts_index(), p.service, p.timeline_epoch);
  CHECK(value);
  auto v = kirino_recording_origin_view(value);
  CHECK(v->media_origin.valid);
  CHECK(v->estimated_utc.valid);
  CHECK(v->head_coverage);
  CHECK_EQ(v->media_origin.value, 500000);
  CHECK_EQ(v->estimated_utc.value, 1500000 - int64_t(13 * 60 * 60) * 1000000);
  kirino_recording_origin_release(value);
  kirino_dvr_release(d);
}

void fresh_reception_head_uses_raw_origin_after_restart() {
  auto wire = [](const Stream &stream, size_t stride) {
    Bytes bytes;
    for (size_t at = 0; at < stream.bytes.size(); at += 188) {
      if (stride == 192)
        bytes.insert(bytes.end(), {0, 0, 0, uint8_t(at / 188)});
      bytes.insert(bytes.end(), stream.bytes.begin() + at, stream.bytes.begin() + at + 188);
      if (stride == 204)
        bytes.insert(bytes.end(), 16, 0);
    }
    return bytes;
  };
  for (size_t stride : {188u, 192u, 204u}) {
    auto d = make_dvr();
    CHECK_EQ(kirino_dvr_bind_source(d, {901}, 1, 1, nullptr), KIRINO_OK);
    Stream first;
    first.headers();
    first.pcr(90000);
    first.pes(90000, mpeg2());
    first.utc(1);
    first.pcr(180000);
    first.pes(180000, mpeg2());
    auto initial = wire(first, stride);
    CHECK_EQ(kirino_dvr_feed(d, initial.data(), initial.size(), 0, nullptr), KIRINO_OK);
    auto before = first_position(d);
    auto known = origin(d->ts_index(), before.service, before.timeline_epoch);
    CHECK(known);
    auto old = *kirino_recording_origin_view(known);
    CHECK(old.estimated_utc.valid);
    CHECK_EQ(old.estimated_utc.value, 1000000);
    kirino_recording_origin_release(known);
    auto normalizedBegin = d->received_end;
    CHECK_GT(normalizedBegin, 0u);
    CHECK_EQ(kirino_dvr_restart_bound(d, {902}, 2, 2, nullptr), KIRINO_OK);
    CHECK(d->id != before.dvr_id);
    CHECK_EQ(d->received_end, normalizedBegin);
    CHECK_EQ(d->raw_source.value, 902u);
    CHECK_EQ(d->reception_id, 2u);
    CHECK_EQ(d->connection_revision, 2u);
    Stream next;
    next.headers();
    next.pcr(900000);
    next.pes(900000, mpeg2());
    next.utc(2);
    next.pcr(990000);
    next.pes(990000, mpeg2());
    auto raw = wire(next, stride);
    CHECK_EQ(kirino_dvr_feed(d, raw.data(), raw.size(), 0, nullptr), KIRINO_OK);
    auto point = first_position(d);
    CHECK(point.ts.pes_offset >= normalizedBegin);
    auto mapping = d->ts_index()->raw_packet(normalizedBegin);
    CHECK(mapping);
    CHECK_EQ(mapping->first, stride == 192 ? 4u : 0u);
    CHECK_EQ(mapping->second, stride);
    auto value = origin(d->ts_index(), point.service, point.timeline_epoch);
    CHECK(value);
    {
      const auto &view = *kirino_recording_origin_view(value);
      CHECK(view.head_coverage);
      CHECK(view.media_origin.valid);
      CHECK(view.estimated_utc.valid);
      CHECK_EQ(view.media_origin.value, 10000000);
      CHECK_EQ(view.estimated_utc.value, 2000000);
      CHECK(view.origin_identity != old.origin_identity);
      kirino_recording_origin_release(value);
    }
    kirino_dvr_release(d);
    // A new DVR object joining raw input midway must not certify that point as the head.
    d = make_dvr();
    CHECK_EQ(kirino_dvr_bind_source(d, {903}, 3, 3, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_feed(d, raw.data(), raw.size(), stride, nullptr), KIRINO_OK);
    point = first_position(d);
    value = origin(d->ts_index(), point.service, point.timeline_epoch);
    CHECK_EQ(value, nullptr);
    kirino_dvr_release(d);
  }
}

void head_origin_rejects_188_noise_and_prior_gap() {
  for (bool priorGap : {false, true}) {
    auto d = make_dvr();
    if (priorGap) {
      CHECK(d->ts_index());
      d->ts_index()->gap(0);
    }
    Stream s;
    s.headers();
    s.pcr(90000);
    s.pes(90000, mpeg2());
    s.utc(1);
    s.pcr(180000);
    s.pes(180000, mpeg2());
    Bytes bytes;
    if (!priorGap)
      bytes.insert(bytes.end(), 4, 0); // Raw4 is not a head for188-byte TS.
    bytes.insert(bytes.end(), s.bytes.begin(), s.bytes.end());
    CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 0, nullptr), KIRINO_OK);
    auto p = first_position(d);
    CHECK_EQ(origin(d->ts_index(), p.service, p.timeline_epoch), nullptr);
    kirino_dvr_release(d);
  }
}

} // namespace

int main() {
  try {
    pes_without_pts_waits_for_first_timestamped_component();
    pcr_reserved_bits_do_not_change_recording_origin();
    pcr_only_pid_payload_gap_before_head_cannot_establish_origin();
    pcr_payload_gap_cannot_resolve_pending_tot_before_rejection();
    late_tot_establishes_reception_head_before_reader_bootstrap();
    first_pes_before_pcr_and_wrap();
    all_declared_av_including_unsupported_index_type();
    gap_degrades_old_epoch_without_seeding_new_epoch();
    malformed_pcr_and_bad_tot_do_not_establish_date();
    optional_budget_is_reclaimed_before_critical_index_limit();
    split_tot_uses_section_start_bracket();
    clear_preserving_nonzero_reception_does_not_claim_head();
    raw_packet_strides_keep_normalized_origin_coordinates();
    services_keep_independent_pcr_domains_and_origins();
    split_pes_header_requires_contiguous_payload();
    compatible_pmt_keeps_head_but_pat_reappearance_does_not_reprove_it();
    ambiguous_pts_and_reverse_pcr_cannot_finish_a_missing_component_head();
    late_component_after_thirteen_hours_keeps_initial_pts_cycle();
    fresh_reception_head_uses_raw_origin_after_restart();
    head_origin_rejects_188_noise_and_prior_gap();
    std::cout << "DVR reception recording origin passed\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
