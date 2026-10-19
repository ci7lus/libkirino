// SPDX-License-Identifier: MPL-2.0
#include "si/si_work.hpp"
#include "si_fixture.hpp"
#include <cstring>
#include <iostream>
#include <string_view>
using namespace si_test;

namespace {
Bytes descriptor(uint8_t tag, Bytes data) {
  Bytes out{tag, uint8_t(data.size())};
  out.insert(out.end(), data.begin(), data.end());
  return out;
}

void append(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }

Bytes short_event(const char *language, char name, Bytes text = {0x0e, 'T'}) {
  Bytes p{uint8_t(language[0]), uint8_t(language[1]), uint8_t(language[2]), 2, 0x0e,
          uint8_t(name),        uint8_t(text.size())};
  append(p, text);
  return descriptor(0x4d, p);
}

Bytes extended(uint8_t n, uint8_t last, char value) {
  return descriptor(0x4e, {uint8_t((n << 4) | last), 'j', 'p', 'n', 6, 2, 0x0e, 'H', 2, 0x0e,
                           uint8_t(value), 2, 0x0e, uint8_t('a' + n)});
}

Bytes information(Bytes descriptors, uint8_t version = 0, uint8_t number = 0, bool empty = false,
                  uint8_t table = 0x4e) {
  Bytes payload{0, 42, 0, 7, 1, table};
  if (!empty) {
    u16(payload, 1000 + number);
    append(payload, {0x9e, 0x8b, 0x09, 0, 0, 0, 0x30, 0, uint8_t(0x80 | (descriptors.size() >> 8)),
                     uint8_t(descriptors.size())});
    append(payload, descriptors);
  }
  return section(table, 100, version, number, 1, payload);
}

void add_pair(Input &i, const Bytes &descriptors, uint8_t version = 0, bool empty = false,
              uint8_t table = 0x4e) {
  i.add(0x12, information(descriptors, version, 0, empty, table));
  i.add(0x12, information({}, version, 1, true, table));
}

std::string_view text(KirinoSITextView v) { return {v.utf8, v.utf8_size}; }

void rich_views_and_ownership() {
  Bytes descriptors = short_event("eng", 'E');
  append(descriptors, short_event("jpn", 'J'));
  append(descriptors, extended(1, 1, 'B'));
  append(descriptors, extended(0, 1, 'A'));
  append(descriptors, descriptor(0x54, {0x12, 0x34, 0x56, 0x78}));
  append(descriptors, descriptor(0xf1, {1, 2, 3}));
  auto a = analysis();
  Input i;
  add_pair(i, descriptors);
  i.pad();
  feed(a.get(), i);
  KirinoSISnapshot *raw = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &raw), KIRINO_OK);
  Snapshot s(raw, kirino_si_snapshot_release);
  a.reset();
  const auto &v = view(s);
  CHECK_EQ(v.event_count, 1u);
  const auto &e = v.events[0];
  CHECK(e.actual);
  CHECK_EQ(e.short_event_count, 2u);
  CHECK(std::memcmp(e.short_events[0].language, "eng", 3) == 0);
  CHECK_EQ(text(e.short_events[0].name), "Ｅ");
  CHECK_EQ(text(e.short_events[1].name), "Ｊ");
  CHECK_EQ(text(e.short_events[0].text), "Ｔ");
  CHECK_EQ(e.extended_fragment_count, 2u);
  CHECK_EQ(e.extended_fragments[0].number, 1);
  CHECK_EQ(text(e.extended_fragments[0].text), "ｂ");
  CHECK_EQ(e.extended_group_count, 1u);
  CHECK(!e.extended_groups[0].complete);
  CHECK(e.extended_groups[0].issues & KIRINO_SI_EXTENDED_REORDERED);
  CHECK_EQ(e.extended_groups[0].item_count, 2u);
  CHECK_EQ(text(e.extended_groups[0].items[0].joined_value), "Ａ");
  CHECK_EQ(e.genre_count, 2u);
  CHECK_EQ(e.genres[0].level1, 1);
  CHECK_EQ(e.genres[0].user2, 4);
  CHECK_EQ(e.descriptor_count, 6u);
  CHECK_EQ(e.descriptors[5].support, KIRINO_SI_DESCRIPTOR_UNKNOWN);
  CHECK_EQ(e.descriptors[5].raw_size, 3u);
  CHECK_EQ(e.descriptors[5].raw[2], 3);
  CHECK(e.raw_complete);
  CHECK(e.text_complete);
  CHECK(!e.descriptors_complete);
  CHECK_EQ(v.section_count, 0u);
}

void incomplete_fragments_and_text() {
  for (int variant = 0; variant < 4; ++variant) {
    auto d = short_event("jpn", 'J', variant == 2 ? Bytes{0x1b} : Bytes{0x0e, 'T'});
    append(d, extended(0, 1, 'A'));
    if (variant != 0)
      append(d, extended(variant == 1 ? 0 : 1, 1, 'B'));
    auto a = analysis();
    Input i;
    add_pair(i, d);
    i.pad();
    feed(a.get(), i);
    auto s = snapshot(a.get());
    const auto &e = view(s).events[0];
    if (variant < 2)
      CHECK(!e.extended_groups[0].complete);
    if (variant == 3) {
      CHECK(e.extended_groups[0].complete);
      CHECK(e.text_complete);
    }
    if (variant == 0)
      CHECK(e.extended_groups[0].issues & KIRINO_SI_EXTENDED_MISSING);
    if (variant == 1)
      CHECK(e.extended_groups[0].issues & KIRINO_SI_EXTENDED_CONFLICT);
    if (variant == 2)
      CHECK(!e.short_events[0].text.complete);
  }
}

void absence_requires_complete_receipt_and_preserves_old_version() {
  auto a = analysis();
  Input i;
  add_pair(i, short_event("jpn", 'P'));
  i.pad();
  feed(a.get(), i);
  auto old = snapshot(a.get());
  const auto original_offset = view(old).events[0].observed_offset;
  size_t offset = i.bytes.size();
  i.bytes.clear();
  i.add(0x12, information({}, 1, 0, true));
  feed(a.get(), i, offset);
  offset += i.bytes.size();
  auto partial = snapshot(a.get());
  CHECK_EQ(view(partial).event_count, 1u);
  CHECK_EQ(view(partial).events[0].observed_offset, original_offset);
  CHECK_EQ(view(partial).acquisition.events.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(view(partial).programs[0].acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  i.bytes.clear();
  i.add(0x12, information({}, 1, 1, true));
  feed(a.get(), i, offset);
  auto absent = snapshot(a.get());
  CHECK_EQ(view(absent).event_count, 0u);
  CHECK_EQ(view(absent).acquisition.events.state, KIRINO_ACQUISITION_ABSENT);
  CHECK_EQ(view(absent).program_count, 2u);
  for (size_t n = 0; n < view(absent).program_count; ++n) {
    CHECK(view(absent).programs[n].has_publication);
    CHECK_EQ(view(absent).programs[n].acquisition.state, KIRINO_ACQUISITION_ABSENT);
  }
  CHECK_EQ(view(old).event_count, 1u);
  for (bool corrupt : {false, true}) {
    auto missing = analysis();
    Input bytes;
    if (corrupt) {
      auto bad = information({}, 0, 0, true);
      bad.back() ^= 1;
      bytes.add(0x12, bad);
    }
    bytes.pad();
    feed(missing.get(), bytes);
    CHECK_EQ(kirino_analysis_finish(missing.get()), KIRINO_OK);
    KirinoAcquisitionSummary summary{};
    kirino_analysis_query(missing.get(), &summary);
    CHECK(summary.events.state != KIRINO_ACQUISITION_ABSENT);
  }
}

void actual_other_and_unchanged_work() {
  auto a = analysis();
  Input i;
  add_pair(i, short_event("jpn", 'A'));
  add_pair(i, short_event("eng", 'O'), 0, false, 0x4f);
  i.pad();
  feed(a.get(), i);
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).event_count, 2u);
  CHECK(view(s).events[0].actual);
  CHECK(!view(s).events[1].actual);
  auto before = kirino::analysis::work_counts;
  for (int n = 0; n < 1000; ++n) {
    i.bytes.clear();
    add_pair(i, short_event("jpn", 'A'));
    feed(a.get(), i, view(s).input_bytes + uint64_t(n) * i.bytes.size());
    KirinoSISnapshot *next = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &next), KIRINO_OK);
    kirino_si_snapshot_release(next);
  }
  auto after = kirino::analysis::work_counts;
  CHECK_EQ(after.parse, before.parse);
  CHECK_EQ(after.text_decode, before.text_decode);
  CHECK_EQ(after.collection_build, before.collection_build);
  CHECK_EQ(after.raw_copy, before.raw_copy);
}

void service_details_keep_scope_and_network_identity() {
  Input i;
  i.add(0x11, sdt(0, {0x0e, 'A'}));
  auto other = sdt(0, {0x0e, 'O'});
  other.resize(other.size() - 4);
  other[0] = 0x46;
  other[9] = 8;
  checksum(other);
  i.add(0x11, other);
  i.pad();
  auto a = analysis();
  feed(a.get(), i);
  auto s = snapshot(a.get());
  const auto &v = view(s);
  CHECK_EQ(v.service_count, 0u);
  CHECK_EQ(v.service_details_count, 2u);
  CHECK(v.service_details[0].actual);
  CHECK(!v.service_details[1].actual);
  CHECK_EQ(v.service_details[0].original_network_id, 7);
  CHECK_EQ(v.service_details[1].original_network_id, 8);
  CHECK_EQ(text(v.service_details[0].name), "Ａ");
  CHECK_EQ(text(v.service_details[1].name), "Ｏ");
}

void caption_component_timing_is_owned() {
  auto a = analysis();
  Input i;
  i.add(0, pat());
  Bytes body{0xe1, 0x20, 0xf0, 0};
  auto component = [&](uint8_t pid, Bytes descriptors) {
    append(body, {6, 0xe1, pid, 0xf0, uint8_t(descriptors.size())});
    append(body, descriptors);
  };
  component(0x20, {0x52, 1, 0x30, 0xfd, 3, 0, 8, 0x3d});
  component(0x21, {0x52, 1, 0x38, 0xfd, 3, 0, 8, 0x3c});
  component(0x22, {0x52, 1, 0x39, 0xfd, 3, 0, 8, 0x3e});
  component(0x23, {0x52, 1, 0x3a, 0xfd, 2, 0, 8});
  component(0x24, {0xfd, 3, 0, 0x12, 0x3f});
  i.add(0x100, section(2, 100, 0, 0, 0, body));
  i.pad();
  feed(a.get(), i);
  auto s = snapshot(a.get());
  a.reset();
  const auto &v = view(s);
  CHECK_EQ(v.service_count, 1u);
  CHECK_EQ(v.services[0].component_count, 5u);
  const auto *c = v.services[0].components;
  for (unsigned n = 0; n < 4; ++n) {
    CHECK(c[n].has_data_component_id);
    CHECK_EQ(c[n].data_component_id, 8);
    CHECK_EQ(c[n].has_caption_timing, n < 3);
  }
  CHECK_EQ(c[0].caption_timing, 1);
  CHECK_EQ(c[1].caption_timing, 0);
  CHECK_EQ(c[2].caption_timing, 2);
  CHECK(c[4].has_data_component_id);
  CHECK_EQ(c[4].data_component_id, 0x12);
  CHECK(!c[4].has_caption_timing);
}
} // namespace

int main() {
  rich_views_and_ownership();
  incomplete_fragments_and_text();
  absence_requires_complete_receipt_and_preserves_old_version();
  actual_other_and_unchanged_work();
  service_details_keep_scope_and_network_identity();
  caption_component_timing_is_owned();
  std::cout << "si_information: 6/6 cases passed\n";
}
