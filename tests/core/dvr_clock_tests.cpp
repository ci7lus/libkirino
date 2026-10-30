// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "clock_fixture.hpp"
#include "timing/clock_map.hpp"
#include "timing/dvr_clock.hpp"
#include <iostream>
using namespace kirino::time;

KirinoDVRClockBinding binding() {
  KirinoDVRClockBinding c{};
  c.coordinate_kind = KIRINO_DVR_NORMALIZED_TS;
  c.dvr_id = 1;
  c.source = {7};
  c.service = {{7}, 9};
  c.ts_service_id = 100;
  c.timeline_epoch = 3;
  c.bootstrap_end = 188 * 8;
  c.pcr_offset = 188;
  c.raw_pcr90k = (uint64_t(1) << 33) - 90000;
  c.expanded_pcr90k = int64_t(c.raw_pcr90k);
  c.target_pts90k = (int64_t(1) << 33) + 9000;
  return c;
}

void test_audio_video_share_expanded_domain_and_keep_reorder() {
  auto c = binding();
  CHECK(valid_dvr_clock(c, {7}, 100));
  DVRClock clock(c);
  TimestampOutput out;
  CHECK_EQ(clock.normalize({4500, 4500, 1024, false}, out), NormalizeStatus::ok);
  CHECK_EQ(*out.pts_ticks, (int64_t(1) << 33) + 4500);
  CHECK_EQ(clock.normalize({18000, int64_t((uint64_t(1) << 33) - 4500), 3000, false}, out),
           NormalizeStatus::ok);
  CHECK_EQ(*out.pts_ticks, (int64_t(1) << 33) + 18000);
  CHECK_EQ(*out.dts_ticks, (int64_t(1) << 33) - 4500);
  CHECK_EQ(clock.normalize({9000, 0, 3000, false}, out), NormalizeStatus::ok);
  CHECK_EQ(*out.pts_ticks, (int64_t(1) << 33) + 9000);
  CHECK_EQ(clock.normalize({{}, {}, {}, false}, out), NormalizeStatus::ok);
  CHECK(!out.pts_ticks);
}

void test_wrong_scope_and_half_wrap_are_rejected() {
  auto c = binding();
  CHECK(!valid_dvr_clock(c, {8}, 100));
  CHECK(!valid_dvr_clock(c, {7}, 101));
  auto bad = c;
  bad.service.source = {8};
  CHECK(!valid_dvr_clock(bad, {7}, 100));
  bad = c;
  bad.timeline_epoch = 0;
  CHECK(!valid_dvr_clock(bad, {7}, 100));
  bad = c;
  bad.pcr_offset = bad.bootstrap_end;
  CHECK(!valid_dvr_clock(bad, {7}, 100));
  bad = c;
  bad.expanded_pcr90k++;
  CHECK(!valid_dvr_clock(bad, {7}, 100));
  DVRClock clock(c);
  TimestampOutput out;
  CHECK_EQ(
      clock.normalize({int64_t((c.raw_pcr90k + (uint64_t(1) << 32)) & ((uint64_t(1) << 33) - 1)),
                       {},
                       {},
                       false},
                      out),
      NormalizeStatus::invalid_argument);
}

void test_negative_expanded_time_is_preserved() {
  auto c = binding();
  c.expanded_pcr90k = -90000;
  c.target_pts90k = -45000;
  CHECK(valid_dvr_clock(c, {7}, 100));
  DVRClock clock(c);
  TimestampOutput out;
  CHECK_EQ(clock.normalize({int64_t((uint64_t(1) << 33) - 45000), {}, {}, false}, out),
           NormalizeStatus::ok);
  CHECK_EQ(*out.pts_ticks, -45000);
}

void test_playback_clock_journal_keeps_seed_across_probe_rewind() {
  auto analysis = clock_test::analysis_clock();
  auto c = binding();
  c.source = kirino_source_identity_id(analysis->ts()->identity);
  c.service.source = c.source;
  c.expanded_pcr90k += (int64_t(1) << 33);
  c.target_pts90k += (int64_t(1) << 33);
  CHECK(analysis->ts()->clocks->seed_dvr(c));
  for (unsigned n = 0; n < 2; ++n) {
    if (n)
      CHECK_EQ(kirino_analysis_begin_epoch(analysis.get(), 0, nullptr), KIRINO_OK);
    clock_test::Stream stream;
    stream.headers();
    stream.pcr(c.raw_pcr90k);
    stream.pes(4500);
    stream.pcr(9000);
    clock_test::feed(analysis.get(), stream);
    auto snapshot = clock_test::snapshot_clock(analysis.get());
    auto v = kirino_clock_snapshot_view(snapshot.get());
    CHECK_EQ(v->point_count, 1u);
    int64_t expected = 0;
    CHECK(rescale_to_microseconds((int64_t(2) << 33) + 4500, {1, 90000}, expected));
    CHECK_EQ(v->points[0].stamp.time.value, expected);
  }
}

int main() {
  try {
    test_audio_video_share_expanded_domain_and_keep_reorder();
    test_wrong_scope_and_half_wrap_are_rejected();
    test_negative_expanded_time_is_preserved();
    test_playback_clock_journal_keeps_seed_across_probe_rewind();
    std::cout << "dvr_clock: 4 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
