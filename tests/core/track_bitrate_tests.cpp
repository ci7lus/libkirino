// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "timing/track_bitrate.hpp"
#include <iostream>

namespace {
using kirino::timing::TrackBitrates;

KirinoPacketView packet(int64_t microseconds, size_t bytes = 100) {
  KirinoPacketView p{};
  p.track = {{1}, 1};
  p.service = {{1}, 2};
  p.observation = {{1}, 1};
  p.configuration_revision = 1;
  p.dts = {microseconds, 1'000'000, 0, true};
  p.payload_size = bytes;
  return p;
}

void equal_timestamps_share_the_same_window() {
  TrackBitrates rates;
  KirinoTrackBitrate rate{};
  rates.observe(packet(0));
  rates.observe(packet(0, 200));
  rates.observe(packet(500'000));
  rates.observe(packet(1'000'000));
  CHECK_EQ(rates.copy(&rate, 1), 1u);
  CHECK_EQ(rate.payload_bytes, 400u);
  CHECK_EQ(rate.bits_per_second, 3200.0);
  CHECK_EQ(rate.end_us, 1'000'000);

  rates.observe(packet(1'000'000, 200));
  rates.observe(packet(2'000'000));
  CHECK_EQ(rates.copy(&rate, 1), 1u);
  CHECK_EQ(rate.payload_bytes, 300u);
}

void windows_follow_configuration_and_epoch() {
  TrackBitrates rates;
  rates.observe(packet(0));
  rates.observe(packet(1'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);

  auto next = packet(2'000'000);
  next.configuration_revision = 2;
  rates.observe(next);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  rates.observe(packet(3'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  next.dts.value = 3'000'000;
  rates.observe(next);
  CHECK_EQ(rates.copy(nullptr, 0), 1u);

  next.epoch = 1;
  next.dts.epoch = 1;
  rates.observe(next);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  next.dts.value = 4'000'000;
  rates.observe(next);
  CHECK_EQ(rates.copy(nullptr, 0), 1u);
  next.observation.acquisition_epoch = 2;
  rates.observe(next);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
}

void changing_time_basis_restarts_the_window() {
  TrackBitrates rates;
  rates.observe(packet(0));
  rates.observe(packet(1'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);

  auto next = packet(2'000'000);
  next.dts.valid = false;
  next.pts = {180'000, 90'000, 0, true};
  rates.observe(next);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  next.pts.value = 270'000;
  rates.observe(next);
  KirinoTrackBitrate rate{};
  CHECK_EQ(rates.copy(&rate, 1), 1u);
  CHECK_EQ(rate.begin_us, 2'000'000);
  CHECK_EQ(rate.payload_bytes, 100u);
}

void discontinuous_or_missing_times_clear_the_window() {
  TrackBitrates rates;
  rates.observe(packet(0));
  rates.observe(packet(1'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);
  rates.observe(packet(500'000));
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  rates.observe(packet(1'500'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);
  rates.observe(packet(10'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  rates.observe(packet(11'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);

  auto corrupted = packet(12'000'000);
  corrupted.corrupt = true;
  rates.observe(corrupted);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  rates.observe(packet(13'000'000));
  rates.observe(packet(14'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);
  auto undated = packet(15'000'000);
  undated.dts.valid = false;
  rates.observe(undated);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
}

void extreme_times_and_payload_sizes_stay_bounded() {
  TrackBitrates rates;
  auto distant = packet(INT64_MAX);
  distant.dts.timescale = 1;
  rates.observe(distant);
  CHECK_EQ(rates.copy(nullptr, 0), 0u);
  rates.observe(packet(INT64_MIN));
  rates.observe(packet(INT64_MAX));
  CHECK_EQ(rates.copy(nullptr, 0), 0u);

  rates.clear();
  rates.observe(packet(0, SIZE_MAX));
  rates.observe(packet(0));
  rates.observe(packet(1'000'000));
  rates.observe(packet(2'000'000));
  KirinoTrackBitrate rate{};
  CHECK_EQ(rates.copy(&rate, 1), 1u);
  CHECK_EQ(rate.begin_us, 1'000'000);
  CHECK_EQ(rate.payload_bytes, 100u);
}

void tracks_have_independent_windows_and_bounded_capacity() {
  TrackBitrates rates;
  rates.observe(packet(0));
  auto second = packet(0);
  second.track.value = 2;
  rates.observe(second);
  rates.observe(packet(1'000'000));
  CHECK_EQ(rates.copy(nullptr, 0), 1u);
  second.dts.value = 1'000'000;
  rates.observe(second);
  CHECK_EQ(rates.copy(nullptr, 0), 2u);

  for (size_t track = 3; track <= size_t(KIRINO_MAX_TRACK_BITRATES) + 1; ++track) {
    auto next = packet(0);
    next.track.value = track;
    rates.observe(next);
    next.dts.value = 1'000'000;
    rates.observe(next);
  }
  CHECK_EQ(rates.copy(nullptr, 0), size_t(KIRINO_MAX_TRACK_BITRATES));
  KirinoTrackBitrate rate{};
  CHECK_EQ(rates.copy(&rate, 1), 1u);

  KirinoDemuxRunView retired{};
  retired.track.id = {{1}, 1};
  retired.track.observation = {{1}, 1};
  retired.track.configuration_revision = 1;
  rates.retire(retired);
  CHECK_EQ(rates.copy(nullptr, 0), size_t(KIRINO_MAX_TRACK_BITRATES - 1));
}
} // namespace

int main() {
  try {
    equal_timestamps_share_the_same_window();
    windows_follow_configuration_and_epoch();
    changing_time_basis_restarts_the_window();
    discontinuous_or_missing_times_clear_the_window();
    extreme_times_and_payload_sizes_stay_bounded();
    tracks_have_independent_windows_and_bounded_capacity();
    std::cout << "PASS track bitrate\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
