// SPDX-License-Identifier: MPL-2.0
#include "carousel_fixture.hpp"
#include "commercial/end_marker.hpp"
#include <algorithm>
#include <iostream>
#include <string_view>

namespace {
using namespace kirino::commercial;
using si_test::Input;
constexpr uint16_t kService = 100, kPmt = 0x100, kAudio = 0x101, kPcr = 0x105, kEventPid = 0x150;
constexpr EndMarkerInterval kInterval{900'000, 2'300'000};

void add_clock(Input &input, uint64_t ticks) {
  std::array<uint8_t, 188> packet;
  packet.fill(0xff);
  packet[0] = 0x47;
  packet[1] = uint8_t(kPcr >> 8);
  packet[2] = uint8_t(kPcr);
  packet[3] = 0x20;
  packet[4] = 183;
  packet[5] = 0x10;
  packet[6] = uint8_t(ticks >> 25);
  packet[7] = uint8_t(ticks >> 17);
  packet[8] = uint8_t(ticks >> 9);
  packet[9] = uint8_t(ticks >> 1);
  packet[10] = uint8_t((ticks & 1) << 7 | 0x7e);
  packet[11] = 0;
  input.bytes.insert(input.bytes.end(), packet.begin(), packet.end());
}

Input start(bool second_route = false) {
  Input input;
  input.add(0, si_test::pat());
  si_test::Bytes map{0xe1, 0x05, 0xf0, 0, 0x0f, 0xe1, 0x01, 0xf0, 0};
  for (int i = 0; i <= int(second_route); ++i)
    map.insert(map.end(), {0x0d, 0xe1, uint8_t(0x50 + i), 0xf0, 10, 0x52, 1, uint8_t(0x40 + i),
                           0xfd, 5, 0, 7, 0x1f, 0xf8, 0});
  input.add(kPmt, si_test::section(2, kService, 0, 0, 0, map));
  add_clock(input, 90'000);
  return input;
}

void add_event(Input &input, uint8_t version, uint16_t id, std::string_view text,
               uint8_t data_event = 2, uint16_t group = 0x123, bool bad_crc = false) {
  CHECK_EQ(text.size(), 6u);
  std::array<uint8_t, 19> descriptor{
      0x40, 17, 0x12, 0x30, 0, 0, 0, 0, 0, 0, 1, uint8_t(id >> 8), uint8_t(id)};
  std::copy(text.begin(), text.end(), descriptor.begin() + 13);
  auto section =
      carousel_test::es_section(data_event, group, std::as_bytes(std::span(descriptor)), version);
  if (bad_crc)
    section.back() ^= std::byte{1};
  const auto *bytes = reinterpret_cast<const uint8_t *>(section.data());
  input.add(kEventPid, {bytes, bytes + section.size()});
}

bool confirmed(const Input &input, bool fresh, EndMarkerInterval interval = kInterval) {
  return check_break_end_marker(input.bytes, kService, kAudio, interval, fresh) ==
         EndMarkerStatus::confirmed;
}

void a_missing_event_route_differs_from_a_broken_marker_scan() {
  const auto status = [](const Input &input) {
    return check_break_end_marker(input.bytes, kService, kAudio, kInterval, true);
  };
  Input input;
  input.add(0, si_test::pat());
  add_clock(input, 90'000);
  add_clock(input, 99'000);
  CHECK(status(input) == EndMarkerStatus::unavailable);
  input.add(kPmt, si_test::section(2, kService, 0, 0, 0,
                                   {0xe1, 0x05, 0xf0, 0, 0x0f, 0xe1, 0x01, 0xf0, 0}));
  add_clock(input, 108'000);
  CHECK(status(input) == EndMarkerStatus::absent);
  auto routed = start();
  CHECK(status(routed) == EndMarkerStatus::unavailable);
  add_clock(routed, 99'000);
  CHECK(status(routed) == EndMarkerStatus::partial);
  CHECK(check_break_end_marker(routed.bytes, kService, kAudio, {1'200'000, 1'600'000}, true) ==
        EndMarkerStatus::unavailable);
  add_clock(routed, 135'000);
  CHECK(status(routed) == EndMarkerStatus::unavailable);
}

void a_negative_scan_is_partial_until_the_clock_covers_the_interval() {
  const auto scan = [](const Input &input, EndMarkerInterval interval) {
    return check_break_end_marker(input.bytes, kService, kAudio, interval, true);
  };
  auto input = start(); // The first clock is at 1.0 s.
  for (uint64_t ticks = 99'000; ticks <= 126'000; ticks += 9'000)
    add_clock(input, ticks);
  CHECK(scan(input, {1'100'000, 1'500'000}) == EndMarkerStatus::partial);
  add_clock(input, 135'000);
  CHECK(scan(input, {1'100'000, 1'500'000}) == EndMarkerStatus::absent);
  CHECK(scan(input, {900'000, 1'500'000}) == EndMarkerStatus::partial);
}

void a_window_cut_before_the_next_clock_does_not_rule_out_an_end() {
  for (bool fresh : {false, true}) {
    auto input = start();
    add_clock(input, 99'000);
    add_event(input, 13, 8, "NC011 ");
    add_event(input, fresh ? 14 : 12, 9, "CM_END");
    CHECK(check_break_end_marker(input.bytes, kService, kAudio, kInterval, fresh) ==
          EndMarkerStatus::unavailable);
    add_clock(input, 108'000);
    CHECK(confirmed(input, fresh));
  }
}

void notice_age_includes_both_clock_brackets() {
  for (bool fresh : {false, true}) {
    for (uint64_t age : {81'000, 85'500, 90'000, 99'000}) {
      auto input = start();
      add_event(input, 13, 8, "NC011 ");
      for (uint64_t at = 9'000; at < age; at += 9'000)
        add_clock(input, 90'000 + at);
      add_clock(input, 90'000 + age);
      add_event(input, fresh ? 14 : 12, 9, "CM_END");
      add_clock(input, 99'000 + age);
      CHECK_EQ(confirmed(input, fresh), age == 81'000);
    }
  }
}

Input interleaved_notice() {
  auto input = start();
  add_event(input, 20, 8, "NC011 ");
  add_event(input, 21, 100, "OA0000");
  for (uint64_t t = 99'000; t <= 180'000; t += 9'000)
    add_clock(input, t);
  return input;
}

void identical_notice_retransmission_only_supports_a_fresh_end() {
  for (bool fresh_end : {false, true}) {
    auto input = interleaved_notice();
    add_event(input, 20, 8, "NC011 ");
    add_event(input, fresh_end ? 22 : 13, 9, "CM_END");
    add_clock(input, 189'000);
    CHECK_EQ(confirmed(input, true), fresh_end);
    CHECK(!confirmed(input, false));
  }
}

void changed_or_unadmitted_notices_cannot_refresh_the_clock() {
  for (auto text : {"NC012 ", "NC0x1 "}) {
    auto input = interleaved_notice();
    add_event(input, 20, 8, text);
    add_event(input, 22, 9, "CM_END");
    add_clock(input, 189'000);
    CHECK(!confirmed(input, true));
  }
  auto input = start();
  add_event(input, 21, 100, "OA0000");
  add_event(input, 20, 8, "NC011 ");
  add_event(input, 22, 9, "CM_END");
  add_clock(input, 99'000);
  CHECK(!confirmed(input, true));

  input = interleaved_notice();
  add_event(input, 20, 7, "NC011 ");
  add_event(input, 22, 8, "CM_END");
  add_clock(input, 189'000);
  CHECK(!confirmed(input, true));
}

void marker_replay_does_not_move_the_confirmation_interval() {
  for (bool fresh : {false, true}) {
    auto input = start();
    add_event(input, 13, 8, "NC011 ");
    add_event(input, fresh ? 14 : 12, 9, "CM_END");
    add_clock(input, 99'000);
    add_event(input, 13, 8, "NC011 ");
    add_event(input, fresh ? 14 : 12, 9, "CM_END");
    add_clock(input, 108'000);
    CHECK(!confirmed(input, fresh, {1'100'000, 1'250'000}));
  }
}

void conflicts_and_clock_gaps_invalidate_notice_evidence() {
  for (bool clock_gap : {false, true}) {
    auto input = interleaved_notice();
    add_event(input, 20, 8, "NC011 ");
    if (clock_gap)
      add_clock(input, 207'000);
    else {
      add_event(input, 21, 100, "OA0001");
      add_event(input, 20, 8, "NC011 ");
    }
    add_event(input, 22, 9, "CM_END");
    add_clock(input, clock_gap ? 216'000 : 189'000);
    CHECK(!confirmed(input, true, {900'000, 2'500'000}));
    CHECK(check_break_end_marker(input.bytes, kService, kAudio, kInterval, true) ==
          EndMarkerStatus::unavailable);
  }
}

void a_transport_gap_invalidates_the_retransmitted_notice() {
  auto input = interleaved_notice();
  ++input.cc[kEventPid];
  add_event(input, 20, 8, "NC011 ");
  add_event(input, 22, 9, "CM_END");
  add_clock(input, 189'000);
  CHECK(!confirmed(input, true));
  CHECK(check_break_end_marker(input.bytes, kService, kAudio, kInterval, true) ==
        EndMarkerStatus::unavailable);
}

void only_unrelated_carousel_loss_leaves_a_negative_scan_usable() {
  for (bool had_event : {false, true}) {
    auto input = start(true);
    if (had_event)
      add_event(input, 20, 8, "NC011 ");
    else
      input.add(kEventPid, si_test::section(0x3b, 1, 0, 0, 0, {1}));
    ++input.cc[kEventPid];
    input.add(kEventPid, si_test::section(0x3b, 1, 1, 0, 0, {2}));
    add_clock(input, 99'000);
    CHECK(check_break_end_marker(input.bytes, kService, kAudio, kInterval, true) ==
          (had_event ? EndMarkerStatus::unavailable : EndMarkerStatus::partial));
  }
}

void only_matching_scope_sequence_and_valid_crc_confirm() {
  enum class Fault { none, sequence, data_event, group, end_crc, notice_crc };
  for (auto fault : {Fault::none, Fault::sequence, Fault::data_event, Fault::group, Fault::end_crc,
                     Fault::notice_crc}) {
    auto input = interleaved_notice();
    add_event(input, 20, 8, "NC011 ", 2, 0x123, fault == Fault::notice_crc);
    add_event(input, 22, fault == Fault::sequence ? 10 : 9, "CM_END",
              fault == Fault::data_event ? 3 : 2, fault == Fault::group ? 0x124 : 0x123,
              fault == Fault::end_crc);
    add_clock(input, 189'000);
    CHECK_EQ(confirmed(input, true), fault == Fault::none);
    if (fault == Fault::end_crc || fault == Fault::notice_crc)
      CHECK(check_break_end_marker(input.bytes, kService, kAudio, kInterval, true) ==
            EndMarkerStatus::unavailable);
  }
}

void legacy_confirmation_keeps_its_version_scope() {
  auto input = start();
  add_event(input, 20, 8, "NC011 ");
  add_event(input, 21, 100, "OA0000");
  add_event(input, 13, 9, "CM_END");
  add_clock(input, 99'000);
  CHECK(!confirmed(input, false));

  input = start();
  add_event(input, 20, 8, "NC011 ");
  add_event(input, 21, 16, "NC012 ");
  add_event(input, 13, 17, "CM_END");
  add_clock(input, 99'000);
  CHECK(confirmed(input, false));
  CHECK(!confirmed(input, true));
}
} // namespace

int main() {
  try {
    a_missing_event_route_differs_from_a_broken_marker_scan();
    a_negative_scan_is_partial_until_the_clock_covers_the_interval();
    a_window_cut_before_the_next_clock_does_not_rule_out_an_end();
    notice_age_includes_both_clock_brackets();
    identical_notice_retransmission_only_supports_a_fresh_end();
    changed_or_unadmitted_notices_cannot_refresh_the_clock();
    marker_replay_does_not_move_the_confirmation_interval();
    conflicts_and_clock_gaps_invalidate_notice_evidence();
    a_transport_gap_invalidates_the_retransmitted_notice();
    only_unrelated_carousel_loss_leaves_a_negative_scan_usable();
    only_matching_scope_sequence_and_valid_crc_confirm();
    legacy_confirmation_keeps_its_version_scope();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
