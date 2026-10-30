// SPDX-License-Identifier: MPL-2.0
#include "broadcast/raw_journal.hpp"
#include "si/detail/section_assembler.hpp"
#include "si/detail/table_parser.hpp"
#include "si/detail/time_table.hpp"
#include "si/si_internal.hpp"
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
  CHECK(e.subject.actual);
  CHECK_EQ(e.subject.kind, KIRINO_TRANSPORT_TS);
  CHECK_EQ(e.source.kind, KIRINO_TRANSPORT_TS);
  CHECK_EQ(e.source.table_id, 0x4e);
  CHECK_EQ(e.source.value.ts.pid, 0x12);
  CHECK_EQ(e.association.state, KIRINO_SI_ASSOCIATION_UNRESOLVED);
  CHECK_EQ(e.association.service.value, 0u);
  CHECK_EQ(e.details.ts.short_event_count, 2u);
  CHECK_EQ(e.details.ts.short_events[0].name.encoding, KIRINO_SI_TEXT_ARIB);
  CHECK(std::memcmp(e.details.ts.short_events[0].language, "eng", 3) == 0);
  CHECK_EQ(text(e.details.ts.short_events[0].name), "Ｅ");
  CHECK_EQ(text(e.details.ts.short_events[1].name), "Ｊ");
  CHECK_EQ(text(e.details.ts.short_events[0].text), "Ｔ");
  CHECK_EQ(e.details.ts.extended_fragment_count, 2u);
  CHECK_EQ(e.details.ts.extended_fragments[0].number, 1);
  CHECK_EQ(text(e.details.ts.extended_fragments[0].text), "ｂ");
  CHECK_EQ(e.details.ts.extended_group_count, 1u);
  CHECK(!e.details.ts.extended_groups[0].complete);
  CHECK(e.details.ts.extended_groups[0].issues & KIRINO_SI_EXTENDED_REORDERED);
  CHECK_EQ(e.details.ts.extended_groups[0].item_count, 2u);
  CHECK_EQ(text(e.details.ts.extended_groups[0].items[0].joined_value), "Ａ");
  CHECK_EQ(e.genre_count, 2u);
  CHECK_EQ(e.genres[0].level1, 1);
  CHECK_EQ(e.genres[0].user2, 4);
  CHECK_EQ(e.details.ts.descriptor_count, 6u);
  CHECK_EQ(e.details.ts.descriptors[5].support, KIRINO_SI_DESCRIPTOR_UNKNOWN);
  CHECK_EQ(e.details.ts.descriptors[5].raw_size, 3u);
  CHECK_EQ(e.details.ts.descriptors[5].raw[2], 3);
  CHECK(e.details.ts.raw_complete);
  CHECK(e.details.ts.text_complete);
  CHECK(!e.details.ts.descriptors_complete);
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
      CHECK(!e.details.ts.extended_groups[0].complete);
    if (variant == 3) {
      CHECK(e.details.ts.extended_groups[0].complete);
      CHECK(e.details.ts.text_complete);
    }
    if (variant == 0)
      CHECK(e.details.ts.extended_groups[0].issues & KIRINO_SI_EXTENDED_MISSING);
    if (variant == 1)
      CHECK(e.details.ts.extended_groups[0].issues & KIRINO_SI_EXTENDED_CONFLICT);
    if (variant == 2)
      CHECK(!e.details.ts.short_events[0].text.complete);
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
  CHECK(view(s).events[0].subject.actual);
  CHECK(!view(s).events[1].subject.actual);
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
  CHECK(v.service_details[0].subject.actual);
  CHECK(!v.service_details[1].subject.actual);
  CHECK_EQ(v.service_details[0].subject.value.ts.original_network_id, 7);
  CHECK_EQ(v.service_details[1].subject.value.ts.original_network_id, 8);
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
    CHECK(c[n].details.ts.has_data_component_id);
    CHECK_EQ(c[n].details.ts.data_component_id, 8);
    CHECK_EQ(c[n].details.ts.has_caption_timing, n < 3);
  }
  CHECK_EQ(c[0].details.ts.caption_timing, 1);
  CHECK_EQ(c[1].details.ts.caption_timing, 0);
  CHECK_EQ(c[2].details.ts.caption_timing, 2);
  CHECK(c[4].details.ts.has_data_component_id);
  CHECK_EQ(c[4].details.ts.data_component_id, 0x12);
  CHECK(c[4].details.ts.has_caption_timing);
  CHECK_EQ(c[4].details.ts.caption_timing, 3);
}

std::span<const std::byte> wire_bytes(const Bytes &wire) {
  return {reinterpret_cast<const std::byte *>(wire.data()), wire.size()};
}

void repair_crc(Bytes &wire) {
  wire.resize(wire.size() - 4);
  checksum(wire);
}

void opaque_versions_replace_complete_generations() {
  using namespace kirino::broadcast;
  ProgramAssociationCatalog pat_catalog;
  ProgramMapCatalog pmt_catalog;
  ProgramMapIdentity identity{7, 42, 100, 0x100};
  auto a = analysis();
  for (uint8_t version : {10, 9, 26, 11, 31, 0}) {
    CHECK_EQ(pat_catalog.ingest(wire_bytes(pat(version))), TSSectionStatus::accepted);
    CHECK_EQ(pat_catalog.snapshot()->version, version);
    auto map = pmt();
    map[5] = uint8_t(0xc1 | (version << 1));
    repair_crc(map);
    CHECK_EQ(pmt_catalog.ingest(identity, wire_bytes(map)), TSSectionStatus::accepted);
    CHECK_EQ(pmt_catalog.snapshot()->version, version);
    auto service = sdt(version);
    a->ts()->accept(
        {.pid = 0x11, .bytes = {wire_bytes(service).begin(), wire_bytes(service).end()}});
    CHECK_EQ(a->ts()->tables.begin()->second.published_version, version);
  }
  auto part = [](uint8_t version, uint8_t number) {
    return section(0, 42, version, number, 1, {0, uint8_t(100 + number), 0xe1, number});
  };
  CHECK_EQ(pat_catalog.ingest(wire_bytes(part(20, 0))), TSSectionStatus::incomplete);
  CHECK_EQ(pat_catalog.snapshot()->version, 0);
  CHECK_EQ(pat_catalog.ingest(wire_bytes(part(3, 1))), TSSectionStatus::incomplete);
  CHECK_EQ(pat_catalog.snapshot()->version, 0);
  CHECK_EQ(pat_catalog.ingest(wire_bytes(part(3, 0))), TSSectionStatus::accepted);
  CHECK_EQ(pat_catalog.snapshot()->version, 3);
  auto conflict = part(3, 0);
  conflict[9] = 99;
  repair_crc(conflict);
  CHECK_EQ(pat_catalog.ingest(wire_bytes(conflict)), TSSectionStatus::conflict);
  CHECK_EQ(pat_catalog.snapshot()->version, 3);
}

void map_versions_keep_old_complete_and_isolate_pending() {
  using namespace kirino::broadcast;
  ProgramMapCatalog catalog;
  ProgramMapIdentity identity{7, 42, 100, 0x100};
  auto part = [](uint8_t version, uint8_t number, uint8_t last) {
    return section(2, 100, version, number, last,
                   {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, uint8_t(1 + number), 0xf0, 0});
  };
  for (uint8_t version : {10, 9, 26, 11}) {
    CHECK_EQ(catalog.ingest(identity, wire_bytes(part(version, 0, 0))), TSSectionStatus::accepted);
    CHECK_EQ(catalog.snapshot()->version, version);
  }
  CHECK_EQ(catalog.ingest(identity, wire_bytes(part(27, 0, 1))), TSSectionStatus::incomplete);
  CHECK_EQ(catalog.ingest(identity, wire_bytes(part(8, 1, 1))), TSSectionStatus::incomplete);
  CHECK_EQ(catalog.snapshot()->version, 11);
  CHECK_EQ(catalog.ingest(identity, wire_bytes(part(11, 0, 0))), TSSectionStatus::duplicate);
  CHECK_EQ(catalog.ingest(identity, wire_bytes(part(8, 0, 1))), TSSectionStatus::accepted);
  CHECK_EQ(catalog.snapshot()->version, 8);
  CHECK_EQ(catalog.snapshot()->components.size(), 2u);
  auto bad = part(9, 0, 0);
  bad.back() ^= 1;
  CHECK_EQ(catalog.ingest(identity, wire_bytes(bad)), TSSectionStatus::malformed);
  CHECK_EQ(catalog.snapshot()->version, 8);
  auto next = part(9, 0, 0);
  next[5] &= 0xfe;
  repair_crc(next);
  CHECK_EQ(catalog.ingest(identity, wire_bytes(next)), TSSectionStatus::unsupported);
  CHECK_EQ(catalog.snapshot()->version, 8);
  auto other = identity;
  other.pmt_pid = 0x101;
  CHECK_EQ(catalog.ingest(other, wire_bytes(part(8, 0, 0))), TSSectionStatus::accepted);
  CHECK_EQ(catalog.snapshot()->identity, other);
}

void si_versions_isolate_pending_and_keep_neighbors() {
  auto a = analysis();
  auto accept = [&](Bytes wire) {
    a->ts()->accept({.pid = 0x12, .bytes = {wire_bytes(wire).begin(), wire_bytes(wire).end()}});
  };
  for (uint8_t version : {10, 9, 26, 11}) {
    accept(eit(0, version));
    accept(eit(1, version));
    CHECK_EQ(a->ts()->tables.begin()->second.published_version, version);
  }
  accept(eit(0, 27));
  accept(eit(1, 8));
  CHECK_EQ(a->ts()->tables.begin()->second.published_version, 11);
  CHECK_EQ(a->ts()->tables.begin()->second.pending.size(), 1u);
  accept(eit(0, 11));
  CHECK_EQ(a->ts()->tables.begin()->second.pending.size(), 1u);
  accept(eit(0, 8));
  CHECK_EQ(a->ts()->tables.begin()->second.published_version, 8);
  for (const auto &[number, section] : a->ts()->tables.begin()->second.published) {
    (void)number;
    CHECK_EQ(std::get<kirino::si::EitSnapshot>(section.data->parsed).version_number, 8);
  }
}

void reserved_sdt_keeps_services() {
  auto wire = sdt();
  wire[10] = 0;
  repair_crc(wire);
  auto result = kirino::si::parse_sdt(wire_bytes(wire));
  CHECK(result.valid());
  CHECK_EQ(result.snapshot->services.size(), 1u);
  CHECK(result.snapshot->services[0].service_name.has_value());
  wire.back() ^= 1;
  CHECK(!kirino::si::parse_sdt(wire_bytes(wire)).valid());
}

void raw_known_si_masks_reserved_fields() {
  for (uint8_t id : {0x40, 0x41, 0x42, 0x46, 0x4a, 0x4e, 0x4f, 0x50, 0x6f}) {
    auto wire = section(id, 42, 0, 0, 0, Bytes(6, 0));
    wire[1] &= 0x8f;
    wire[5] &= 0x3f;
    repair_crc(wire);
    kirino::broadcast::RawSection result;
    CHECK(!kirino::broadcast::validate_raw(wire_bytes(wire), result));
    wire[1] &= 0x7f;
    repair_crc(wire);
    CHECK(kirino::broadcast::validate_raw(wire_bytes(wire), result).has_value());
  }
  for (uint8_t id : {0xc4, 0x3b}) {
    auto wire = section(id, 42, 0, 0, 0, Bytes(6, 0));
    wire[1] &= 0x8f;
    repair_crc(wire);
    kirino::broadcast::RawSection result;
    CHECK(kirino::broadcast::validate_raw(wire_bytes(wire), result).has_value());
  }
}

void bounded_service_descriptor_keeps_neighbors() {
  auto wire = sdt();
  wire.insert(wire.end() - 4, 0xaa);
  ++wire[2];
  ++wire[15];
  ++wire[17];
  repair_crc(wire);
  auto parsed = kirino::si::parse_sdt(wire_bytes(wire));
  CHECK(parsed.valid());
  CHECK(parsed.snapshot->services[0].service_name.has_value());
  Bytes payload{0, 7,   0xff, 0,    100, 0xff, 0x80, 5, 0x48, 3, 1,    20, 0,
                0, 101, 0xff, 0x80, 7,   0x48, 5,    1, 0,    2, 0x0e, 'Z'};
  parsed = kirino::si::parse_sdt(wire_bytes(section(0x42, 42, 0, 0, 0, payload)));
  CHECK(parsed.valid());
  CHECK_EQ(parsed.snapshot->services.size(), 2u);
  CHECK(!parsed.snapshot->services[0].service_name);
  CHECK(parsed.snapshot->services[1].service_name.has_value());
}

void inconsistent_pf_topology_keeps_events() {
  auto wire = eit();
  wire[13] = 0;
  repair_crc(wire);
  auto result = kirino::si::parse_eit(wire_bytes(wire));
  CHECK(result.valid());
  CHECK_EQ(result.snapshot->events.size(), 1u);
  CHECK(result.snapshot->partial);
  CHECK(!result.snapshot->complete);
  wire[6] = 2;
  repair_crc(wire);
  CHECK(!kirino::si::parse_eit(wire_bytes(wire)).valid());
  wire = eit();
  wire[0] = 0x50;
  wire[12] = 0;
  wire[13] = 0;
  repair_crc(wire);
  result = kirino::si::parse_eit(wire_bytes(wire));
  CHECK(result.valid());
  CHECK_EQ(result.snapshot->events.size(), 1u);
  CHECK(result.snapshot->partial);
  CHECK(!result.snapshot->complete);
}

void event_local_invalid_clock_and_long_duration() {
  auto wire = eit();
  wire[18] = 0x2a;
  repair_crc(wire);
  auto result = kirino::si::parse_eit(wire_bytes(wire));
  CHECK(result.valid());
  CHECK_EQ(result.snapshot->events[0].start_time.state, kirino::si::TimeState::unknown);
  CHECK_EQ(result.snapshot->events[0].descriptors.size(), 1u);
  auto neighbor = eit(1);
  wire.insert(wire.end() - 4, neighbor.begin() + 14, neighbor.end() - 4);
  auto length = wire.size() - 3;
  wire[1] = uint8_t(0xb0 | (length >> 8));
  wire[2] = uint8_t(length);
  repair_crc(wire);
  result = kirino::si::parse_eit(wire_bytes(wire));
  CHECK(result.valid());
  CHECK_EQ(result.snapshot->events.size(), 2u);
  CHECK_EQ(result.snapshot->events[0].start_time.state, kirino::si::TimeState::unknown);
  CHECK_EQ(result.snapshot->events[1].start_time.state, kirino::si::TimeState::valid);
  wire = eit();
  wire[21] = 0x49;
  repair_crc(wire);
  result = kirino::si::parse_eit(wire_bytes(wire));
  CHECK(result.valid());
  CHECK_EQ(result.snapshot->events[0].duration_seconds.value(), 49u * 3600u + 30u * 60u);
  wire[21] = 0x2a;
  repair_crc(wire);
  result = kirino::si::parse_eit(wire_bytes(wire));
  CHECK(result.valid());
  CHECK(!result.snapshot->events[0].duration_seconds);
}

void bounded_event_descriptors_keep_typed_values() {
  for (auto bytes : {descriptor(0x4d, {'j', 'p', 'n', 2, 0x0e, 'P', 0, 0xaa}),
                     descriptor(0x50, {0xf2, 1, 1, 'j', 'p', 'n'}), descriptor(0x54, Bytes(16, 0)),
                     descriptor(0x4e, {0, 'j', 'p', 'n', 0, 0, 0xaa}),
                     descriptor(0x4e, {0x10, 'j', 'p', 'n', 0, 0})}) {
    auto result = kirino::si::parse_eit(wire_bytes(information(bytes)));
    CHECK(result.valid());
    CHECK_EQ(result.snapshot->events[0].descriptors[0].support,
             kirino::si::SupportStatus::supported);
  }
}

void time_clock_independent_of_reserved_and_optional_fields() {
  kirino::si::TotSnapshot value;
  auto wire = tot();
  wire[1] = 0;
  wire[8] = 0;
  repair_crc(wire);
  CHECK_EQ(kirino::si::parse_tot(wire_bytes(wire), value), kirino::si::ParseStatus::ok);
  auto expected = value.unix_time_seconds;
  wire = tot();
  wire.insert(wire.end() - 4, {0x58, 2, 0});
  wire[2] += 3;
  wire[9] = 3;
  repair_crc(wire);
  CHECK_EQ(kirino::si::parse_tot(wire_bytes(wire), value), kirino::si::ParseStatus::ok);
  CHECK_EQ(value.unix_time_seconds, expected);
  wire[5] = 0x2a;
  repair_crc(wire);
  CHECK_EQ(kirino::si::parse_tot(wire_bytes(wire), value), kirino::si::ParseStatus::malformed);
  wire = tdt();
  wire[1] = 0;
  CHECK_EQ(kirino::si::parse_tdt(wire_bytes(wire), value), kirino::si::ParseStatus::ok);
  auto a = analysis();
  a->ts()->accept({.pid = 0x14, .bytes = {wire_bytes(wire).begin(), wire_bytes(wire).end()}});
  CHECK(a->ts()->broadcast_time.valid);
  wire[5] = 0x2a;
  a->ts()->accept({.pid = 0x14, .bytes = {wire_bytes(wire).begin(), wire_bytes(wire).end()}});
  CHECK_EQ(a->ts()->broadcast_time.value, expected);
  wire = tot();
  wire.back() ^= 1;
  CHECK_EQ(kirino::si::parse_tot(wire_bytes(wire), value), kirino::si::ParseStatus::crc_mismatch);
  wire = tot();
  wire.pop_back();
  CHECK_EQ(kirino::si::parse_tot(wire_bytes(wire), value), kirino::si::ParseStatus::truncated);
}

void known_arib_controls_keep_text() {
  auto kanji = kirino::si::decode_arib(wire_bytes(Bytes{0x1b, 0x24, 0x42, 0x46, 0x7c}), 4096);
  CHECK_EQ(kanji.decode_status, kirino::si::TextDecodeStatus::decoded);
  CHECK_EQ(kanji.utf8.size(), 3u);
  for (uint8_t control :
       {0x00, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x18, 0x1e, 0x1f, 0x80, 0x87, 0x88}) {
    auto text = kirino::si::decode_arib(wire_bytes(Bytes{0x0e, 'A', control, 'B'}), 4096);
    CHECK_EQ(text.utf8.size(), 6u);
    CHECK_EQ(text.decode_status, kirino::si::TextDecodeStatus::decoded_with_fallback);
  }
}

void large_raw_sdt_matches_typed_capacity() {
  Bytes payload{0, 7, 0xff};
  for (uint8_t n = 0; n < 5; ++n) {
    append(payload, {0, uint8_t(100 + n), 0xff, 0x81, 1, 0xee, 255});
    append(payload, Bytes(255, 0));
  }
  auto wire = section(0x42, 42, 0, 0, 0, payload);
  CHECK(kirino::si::parse_sdt(wire_bytes(wire)).valid());
  kirino::broadcast::RawSection result;
  CHECK(!kirino::broadcast::validate_raw(wire_bytes(wire), result));
  auto oversized = section(0x42, 42, 0, 0, 0, Bytes(4090, 0));
  CHECK(kirino::broadcast::validate_raw(wire_bytes(oversized), result).has_value());
  kirino::si::ParseCaps caps;
  caps.max_raw_bytes = 1024;
  CHECK_EQ(kirino::si::parse_sdt(wire_bytes(wire), caps).status,
           kirino::si::ParseStatus::capacity_exceeded);
}
} // namespace

int main() {
  opaque_versions_replace_complete_generations();
  map_versions_keep_old_complete_and_isolate_pending();
  si_versions_isolate_pending_and_keep_neighbors();
  reserved_sdt_keeps_services();
  raw_known_si_masks_reserved_fields();
  bounded_service_descriptor_keeps_neighbors();
  inconsistent_pf_topology_keeps_events();
  event_local_invalid_clock_and_long_duration();
  bounded_event_descriptors_keep_typed_values();
  time_clock_independent_of_reserved_and_optional_fields();
  known_arib_controls_keep_text();
  large_raw_sdt_matches_typed_capacity();
  rich_views_and_ownership();
  incomplete_fragments_and_text();
  absence_requires_complete_receipt_and_preserves_old_version();
  actual_other_and_unchanged_work();
  service_details_keep_scope_and_network_identity();
  caption_component_timing_is_owned();
  std::cout << "si_information: 18/18 cases passed\n";
}
