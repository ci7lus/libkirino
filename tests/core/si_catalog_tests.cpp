// SPDX-License-Identifier: MPL-2.0
#include "si_fixture.hpp"
#include <string_view>
using namespace si_test;

void pat_conflict_test() {
  Input input;
  input.add(0, section(0, 42, 0, 0, 1, {0, 100, 0xe1, 0}));
  input.add(0, section(0, 42, 0, 1, 1, {0, 100, 0xe2, 0}));
  input.pad();
  auto a = analysis();
  feed(a.get(), input);
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).service_count, 0);
  CHECK_EQ(view(s).pat_state, KIRINO_SI_INVALID);
}

void catalog_tests() {
  {
    Input mixed;
    mixed.add(0x11, sdt());
    auto other = sdt();
    other.resize(other.size() - 4);
    other[0] = 0x46;
    other[4] = 43;
    checksum(other);
    mixed.add(0x11, other);
    mixed.add(0x11, sdt());
    auto actual = analysis();
    feed(actual.get(), mixed);
    auto result = snapshot(actual.get());
    CHECK_EQ(view(result).sdt_state, KIRINO_SI_COMPLETE);
    CHECK_EQ(view(result).invalid_sections, 0);
    CHECK_EQ(view(result).section_count, 2);
    CHECK_EQ(view(result).service_details_count, 2);
    CHECK(view(result).service_details[0].actual);
    CHECK(!view(result).service_details[1].actual);
  }
  Input i;
  i.add(0, pat());
  i.add(0x100, pmt());
  i.add(0x11, sdt());
  i.add(0x12, eit());
  i.add(0x12, eit(1));
  i.add(0x14, tot());
  auto a = analysis();
  feed(a.get(), i);
  auto original = snapshot(a.get());
  const auto &v = view(original);
  CHECK_EQ(v.service_count, 1);
  CHECK_EQ(v.services[0].original_network_id, 7);
  CHECK_EQ(v.services[0].transport_stream_id, 42);
  CHECK_EQ(v.services[0].service_id, 100);
  CHECK_EQ(v.services[0].component_count, 1);
  CHECK_EQ(v.services[0].components[0].pid, 0x101);
  CHECK_EQ(v.services[0].components[0].component_tag, 0x30);
  CHECK_EQ(v.event_count, 2);
  CHECK(!v.events[0].following);
  CHECK(v.events[1].following);
  CHECK(v.events[0].start_time.valid);
  CHECK_EQ(v.events[0].start_time.value, 0);
  CHECK_EQ(v.events[0].duration.value, 1800);
  CHECK(v.broadcast_time.valid);
  CHECK_EQ(v.broadcast_time.value, 0);
  // Bad CRC may not replace the last valid version or raw section.
  Input bad;
  auto wire = eit(0, 1);
  wire.back() ^= 1;
  bad.add(0x12, wire);
  feed(a.get(), bad, i.bytes.size());
  auto invalid = snapshot(a.get());
  CHECK_EQ(view(invalid).events[0].version, 0);
  CHECK_GT(view(invalid).invalid_sections, 0);
  // Complete versions publish atomically. One section may not mix with old p/f.
  Input next;
  next.add(0x12, eit(0, 1));
  feed(a.get(), next, i.bytes.size() + bad.bytes.size());
  auto pending = snapshot(a.get());
  CHECK_EQ(view(pending).events[0].version, 0);
  CHECK_EQ(view(pending).eit_state, KIRINO_SI_PARTIAL);
  Input end;
  end.cc[0x12] = 1;
  end.add(0x12, eit(1, 1));
  feed(a.get(), end, i.bytes.size() + bad.bytes.size() + next.bytes.size());
  auto updated = snapshot(a.get());
  CHECK_EQ(view(updated).events[0].version, 1);
  CHECK_EQ(view(updated).events[1].version, 1);
  // Repeated valid sections must not grow the retained catalog.
  size_t before = view(updated).retained_bytes;
  uint64_t offset = i.bytes.size() + bad.bytes.size() + next.bytes.size() + end.bytes.size();
  for (unsigned n = 0; n < 10000; ++n) {
    Input duplicate;
    duplicate.cc[0x12] = uint8_t(2 + n);
    duplicate.add(0x12, eit(1, 1));
    feed(a.get(), duplicate, offset);
    offset += 188;
  }
  auto bounded = snapshot(a.get());
  CHECK_EQ(view(bounded).retained_bytes, before);
  kirino_si_snapshot_retain(original.get());
  auto *retained = original.release();
  a.reset();
  CHECK_EQ(kirino_si_snapshot_view(retained)->events[0].version, 0);
  kirino_si_snapshot_release(retained);
  CHECK_EQ(kirino_si_snapshot_view(retained)->service_count, 1);
  kirino_si_snapshot_release(retained);
  // TDT has no CRC and must independently supply time at finite EOF.
  auto time = analysis();
  Input t;
  t.add(0x14, tdt());
  feed(time.get(), t);
  CHECK_EQ(kirino_analysis_finish(time.get()), KIRINO_OK);
  auto ts = snapshot(time.get());
  CHECK_EQ(view(ts).time_state, KIRINO_SI_COMPLETE);
  CHECK(view(ts).broadcast_time.valid);
  CHECK_EQ(view(ts).broadcast_time.value, 0);
  // Total event cap fails closed without publishing an oversized version.
  KirinoAnalysisConfig cap{};
  cap.max_events = 1;
  auto small = analysis(&cap);
  Input events;
  events.add(0x12, eit());
  events.add(0x12, eit(1));
  events.pad();
  CHECK_EQ(kirino_analysis_feed(small.get(), events.bytes.data(), events.bytes.size(), 0),
           KIRINO_LIMIT);
  auto snap = snapshot(small.get());
  CHECK_LE(view(snap).event_count, 1);
  // Unknown descriptors remain available in raw while known components survive.
  Input unknown;
  unknown.add(0, pat());
  unknown.add(0x100,
              section(2, 100, 0, 0, 0,
                      {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 6, 0x52, 1, 0x30, 0xee, 1, 0x99}));
  unknown.add(0x11, sdt());
  auto extra = analysis();
  feed(extra.get(), unknown);
  auto extra_snapshot = snapshot(extra.get());
  CHECK_EQ(view(extra_snapshot).services[0].component_count, 1);
  bool found_unknown = false;
  for (size_t n = 0; n < view(extra_snapshot).section_count; ++n) {
    const auto &s = view(extra_snapshot).sections[n];
    if (s.table_id == 2)
      found_unknown = s.raw_size > 4 && s.raw[s.raw_size - 7] == 0xee;
  }
  CHECK(found_unknown);
  // A section quota leaves the earlier complete table available.
  KirinoAnalysisConfig quota{};
  quota.max_sections = 1;
  auto one = analysis(&quota);
  CHECK_EQ(kirino_analysis_feed(one.get(), i.bytes.data(), i.bytes.size(), 0), KIRINO_LIMIT);
  auto limited = snapshot(one.get());
  CHECK_LE(view(limited).section_count, 1);
  CHECK_EQ(view(limited).pat_state, KIRINO_SI_COMPLETE);
  // Physical observation order chooses the clock when TOT and TDT coexist.
  auto clock = analysis();
  Input clocks;
  clocks.add(0x14, tot());
  auto later = tdt();
  later[5] = 0x10;
  clocks.add(0x14, later);
  clocks.pad();
  feed(clock.get(), clocks);
  auto latest = snapshot(clock.get());
  CHECK_EQ(view(latest).broadcast_time.value, 3600);
}
