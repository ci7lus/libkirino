// SPDX-License-Identifier: MPL-2.0
#include "si_fixture.hpp"
#include <string_view>
using namespace si_test;

static void selection_only_changes_advance_state_revision() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  auto consumer = analysis(&config);
  Input wire;
  size_t offset = 0;
  const auto append = [&](uint16_t pid, const Bytes &section) {
    wire.add(pid, section);
    wire.pad();
    CHECK_EQ(kirino_analysis_feed(consumer.get(), wire.bytes.data() + offset,
                                  wire.bytes.size() - offset, offset),
             KIRINO_OK);
    offset = wire.bytes.size();
  };
  const auto query = [&] {
    KirinoAcquisitionSummary summary{};
    CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
    return summary;
  };
  append(0, pat());
  append(0x100, pmt());
  auto invalid = pmt();
  invalid[6] = 1;
  invalid.resize(invalid.size() - 4);
  checksum(invalid);
  append(0x100, invalid);
  Bytes association;
  u16(association, 100);
  u16(association, 0xe200);
  append(0, section(0, 42, 1, 0, 0, association));
  append(0x200, pmt());
  const auto available = query();
  CHECK_EQ(available.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(available.components.reasons, KIRINO_ACQUISITION_REASON_INVALID);
  append(0x200, invalid);
  const auto pending = query();
  CHECK_EQ(pending.selection.acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(pending.selection.selected_service.value, 0u);
  CHECK_EQ(pending.components.state, available.components.state);
  CHECK_EQ(pending.components.reasons, available.components.reasons);
  CHECK_EQ(pending.content_revision, available.content_revision);
  CHECK_GT(pending.state_revision, available.state_revision);
  append(0x200, pmt());
  const auto recovered = query();
  CHECK_EQ(recovered.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(recovered.selection.selected_service.value, available.selection.selected_service.value);
  CHECK_EQ(recovered.content_revision, available.content_revision);
  CHECK_GT(recovered.state_revision, pending.state_revision);
}

static void canonical_selection_requires_current_ts_proof() {
  KirinoSourceIdentity *raw_identity = nullptr;
  CHECK_EQ(kirino_source_identity_create(&raw_identity), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      raw_identity, kirino_source_identity_release);
  KirinoAnalysisConfig config{};
  config.identity = identity.get();
  Input original;
  original.add(0, pat());
  original.add(0x100, pmt());
  original.pad();
  auto producer = analysis(&config);
  feed(producer.get(), original);
  auto historical = snapshot(producer.get());
  const auto id = view(historical).services[0].id;
  CHECK(id.value > UINT32_MAX);
  producer.reset();
  config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = id}};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto consumer = analysis(&config);
  KirinoAcquisitionSummary summary{};
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(summary.selection.selected_service.value, 0u);
  KirinoObservationID reset{};
  CHECK_EQ(kirino_analysis_begin_epoch(consumer.get(), 0, &reset), KIRINO_OK);
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(summary.selection.observation.source.value, reset.source.value);
  CHECK_EQ(summary.selection.observation.acquisition_epoch, reset.acquisition_epoch);
  feed(consumer.get(), original);
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(summary.selection.selected_service.value, id.value);
  CHECK_EQ(summary.selection.observation.acquisition_epoch, summary.observation.acquisition_epoch);
  Input unrelated;
  for (uint8_t number : {0, 1}) {
    auto event = eit(number);
    event[8] = 0;
    event[9] = 99;
    event.resize(event.size() - 4);
    checksum(event);
    unrelated.add(0x12, event);
  }
  auto other_service = sdt();
  other_service[3] = 0;
  other_service[4] = 99;
  other_service.resize(other_service.size() - 4);
  checksum(other_service);
  unrelated.add(0x11, other_service);
  unrelated.pad();
  feed(consumer.get(), unrelated, original.bytes.size());
  auto scoped = snapshot(consumer.get());
  CHECK_EQ(view(scoped).event_count, 0u);
  CHECK_EQ(view(scoped).program_count, 0u);
  CHECK_EQ(view(scoped).service_details_count, 0u);
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.events.state, KIRINO_ACQUISITION_UNOBSERVED);
  CHECK_EQ(summary.services.state, KIRINO_ACQUISITION_UNOBSERVED);
  Input retired;
  retired.cc[0] = 1;
  retired.add(0, section(0, 42, 1, 0, 0, {}));
  retired.pad();
  feed(consumer.get(), retired, uint64_t(original.bytes.size()) + unrelated.bytes.size());
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(summary.selection.selected_service.value, 0u);
  Input replacement;
  replacement.cc[0] = 2;
  replacement.cc[0x100] = 1;
  replacement.add(0, pat(2));
  replacement.add(0x100, pmt());
  replacement.pad();
  feed(consumer.get(), replacement,
       uint64_t(original.bytes.size()) + unrelated.bytes.size() + retired.bytes.size());
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(view(snapshot(consumer.get())).service_count, 0u);
  CHECK_EQ(view(historical).services[0].id.value, id.value);
  CHECK_EQ(kirino_analysis_begin_epoch(consumer.get(), 0, &reset), KIRINO_OK);
  CHECK_EQ(kirino_analysis_query(consumer.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(summary.selection.selected_service.value, 0u);
  CHECK_EQ(summary.selection.observation.acquisition_epoch, reset.acquisition_epoch);
}

static void append_component(Bytes &payload, uint16_t pid, uint8_t type, const Bytes &descriptors) {
  payload.push_back(type);
  u16(payload, uint16_t(0xe000 | pid));
  u16(payload, uint16_t(0xf000 | descriptors.size()));
  payload.insert(payload.end(), descriptors.begin(), descriptors.end());
}

static Bytes compatibility_pmt(Bytes audio = {}, Bytes data = {}, Bytes video = {0x52, 1, 0x30}) {
  Bytes payload{0xe1, 1, 0xf0, 0};
  append_component(payload, 0x101, 0x1b, video);
  append_component(payload, 0x102, 0x0f, audio);
  append_component(payload, 0x103, 0x0d, data);
  return section(2, 100, 0, 0, 0, payload);
}

static Snapshot compatibility_snapshot(const Bytes &pmt_wire, const Bytes &pat_wire = pat()) {
  Input input;
  input.add(0, pat_wire);
  input.add(0x100, pmt_wire);
  input.pad();
  auto a = analysis();
  feed(a.get(), input);
  return snapshot(a.get());
}

static void check_compatibility_roster(const Snapshot &snapshot, const Bytes &pmt_wire) {
  const auto &v = view(snapshot);
  CHECK_EQ(v.service_count, 1u);
  CHECK_EQ(v.components_state, KIRINO_SI_COMPLETE);
  CHECK_EQ(v.services[0].component_count, 3u);
  CHECK_EQ(v.services[0].components[0].transport.value.ts.pid, 0x101);
  CHECK_EQ(v.services[0].components[1].transport.value.ts.pid, 0x102);
  CHECK_EQ(v.services[0].components[2].transport.value.ts.pid, 0x103);
  bool preserved = false;
  for (size_t n = 0; n < v.section_count; ++n) {
    const auto &raw = v.sections[n];
    if (raw.table_id == 2)
      preserved =
          raw.raw_size == pmt_wire.size() && std::equal(pmt_wire.begin(), pmt_wire.end(), raw.raw);
  }
  CHECK(preserved);
}

static void replace_checksum(Bytes &wire) {
  wire.resize(wire.size() - 4);
  checksum(wire);
}

void program_table_reserved_fields_preserve_tracks() {
  for (uint8_t bits : {0x00, 0x55, 0xff}) {
    auto association = pat();
    association[1] = uint8_t((association[1] & 0x8f) | (bits & 0x70));
    association[5] = uint8_t((association[5] & 0x3f) | (bits & 0xc0));
    association[10] = uint8_t((association[10] & 0x1f) | (bits & 0xe0));
    replace_checksum(association);
    auto map = compatibility_pmt();
    map[1] = uint8_t((map[1] & 0x8f) | (bits & 0x70));
    map[5] = uint8_t((map[5] & 0x3f) | (bits & 0xc0));
    for (size_t offset : {8, 13, 21, 26})
      map[offset] = uint8_t((map[offset] & 0x1f) | (bits & 0xe0));
    for (size_t offset : {10, 15, 23, 28})
      map[offset] = uint8_t((map[offset] & 0x0f) | (bits & 0xf0));
    replace_checksum(map);
    auto s = compatibility_snapshot(map, association);
    check_compatibility_roster(s, map);
    CHECK_EQ(view(s).inventory_state, KIRINO_SI_COMPLETE);
  }
}

void program_table_syntax_and_descriptor_bounds_remain_required() {
  for (bool association : {false, true}) {
    auto map = compatibility_pmt();
    auto programs = pat();
    auto &wire = association ? programs : map;
    wire[1] &= 0x7f;
    replace_checksum(wire);
    auto s = compatibility_snapshot(map, programs);
    CHECK(view(s).components_state != KIRINO_SI_COMPLETE);
  }
  auto s = compatibility_snapshot(compatibility_pmt({0x0a, 9, 'j'}));
  CHECK(view(s).components_state != KIRINO_SI_COMPLETE);
}

void malformed_optional_pmt_descriptors_preserve_tracks() {
  for (const auto &descriptors :
       std::vector<Bytes>{{0x0a, 3, 'j', 'p', 'n'}, {0xc4, 1, 0}, {0x52, 0}}) {
    const auto wire = compatibility_pmt(descriptors);
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &audio = view(s).services[0].components[1];
    CHECK_EQ(audio.language_count, 0u);
    CHECK(!audio.has_main_component);
  }
  for (const auto &descriptors : std::vector<Bytes>{{0xfd, 1, 0}, {0xfd, 3, 0, 0x0b, 0x20}}) {
    const auto wire = compatibility_pmt({}, descriptors);
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &data = view(s).services[0].components[2];
    CHECK_EQ(data.details.ts.has_data_component_id, descriptors.size() >= 4);
    if (data.details.ts.has_data_component_id)
      CHECK_EQ(data.details.ts.data_component_id, 0x0b);
  }
}

void iso639_trailing_bytes_preserve_complete_languages() {
  for (size_t trailing = 1; trailing <= 3; ++trailing) {
    Bytes descriptors{0x0a, uint8_t(4 + trailing), 'j', 'p', 'n', 2};
    descriptors.insert(descriptors.end(), trailing, 0x99);
    const auto wire = compatibility_pmt(descriptors);
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &audio = view(s).services[0].components[1];
    CHECK_EQ(audio.language_count, 1u);
    CHECK_EQ(audio.languages[0].code[0], 'j');
    CHECK_EQ(audio.languages[0].code[1], 'p');
    CHECK_EQ(audio.languages[0].code[2], 'n');
    CHECK_EQ(audio.languages[0].audio_type, 2);
  }
}

void repeated_pmt_descriptors_preserve_first_valid_metadata() {
  {
    const auto wire = compatibility_pmt({0x52, 2, 0x10, 0xff});
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    CHECK_EQ(view(s).services[0].components[1].component_tag, 0x10);
  }
  for (uint8_t next : {0x10, 0x11}) {
    const auto wire = compatibility_pmt({0x52, 1, 0x10, 0x52, 1, next});
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    CHECK_EQ(view(s).services[0].components[1].component_tag, 0x10);
  }
  const Bytes audio{0xc4, 9, 0xf2, 3, 0x10, 0x0f, 0xff, 0x40, 'j', 'p', 'n'};
  {
    Bytes descriptors{0xc4, 1, 0};
    descriptors.insert(descriptors.end(), audio.begin(), audio.end());
    const auto wire = compatibility_pmt(descriptors);
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    CHECK(view(s).services[0].components[1].main_component);
  }
  for (bool identical : {false, true}) {
    auto descriptors = audio;
    auto next = audio;
    if (!identical) {
      next[7] = 0;
      next[8] = 'e';
      next[9] = 'n';
      next[10] = 'g';
    }
    descriptors.insert(descriptors.end(), next.begin(), next.end());
    const auto wire = compatibility_pmt(descriptors);
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &component = view(s).services[0].components[1];
    CHECK(component.has_main_component);
    CHECK(component.main_component);
    CHECK_EQ(component.language_count, 1u);
    CHECK_EQ(component.languages[0].code[0], 'j');
  }
  for (uint8_t next : {1, 2}) {
    const auto wire = compatibility_pmt({}, {0xfd, 3, 0, 8, 1, 0xfd, 3, 0, 8, next});
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &component = view(s).services[0].components[2];
    CHECK(component.details.ts.has_data_component_id);
    CHECK_EQ(component.details.ts.data_component_id, 8);
    CHECK_EQ(component.details.ts.caption_timing, 1);
  }
  {
    const auto wire = compatibility_pmt({}, {0xfd, 1, 0, 0xfd, 3, 0, 8, 1});
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &component = view(s).services[0].components[2];
    CHECK_EQ(component.details.ts.data_component_id, 8);
    CHECK_EQ(component.details.ts.caption_timing, 1);
  }
}

void stream_identifier_precedes_audio_component_tag() {
  const Bytes audio{0xc4, 9, 0xf2, 3, 0x10, 0x0f, 0xff, 0x40, 'j', 'p', 'n'};
  const Bytes identifier{0x52, 1, 0x12};
  for (bool audio_first : {false, true}) {
    Bytes descriptors = audio_first ? audio : identifier;
    const auto &last = audio_first ? identifier : audio;
    descriptors.insert(descriptors.end(), last.begin(), last.end());
    const auto wire = compatibility_pmt(descriptors);
    auto s = compatibility_snapshot(wire);
    check_compatibility_roster(s, wire);
    const auto &component = view(s).services[0].components[1];
    CHECK_EQ(component.component_tag, 0x12);
    CHECK(component.main_component);
  }
  const auto wire = compatibility_pmt({0x52, 0, 0x52, 1, 0x12});
  auto s = compatibility_snapshot(wire);
  check_compatibility_roster(s, wire);
  CHECK_EQ(view(s).services[0].components[1].component_tag, 0x12);
}

void repeated_component_tags_keep_distinct_track_identities() {
  const auto wire = compatibility_pmt({0x52, 1, 0x30});
  auto s = compatibility_snapshot(wire);
  check_compatibility_roster(s, wire);
  const auto &components = view(s).services[0].components;
  CHECK(components[0].id.value);
  CHECK(components[1].id.value);
  CHECK(components[0].id.value != components[1].id.value);
}

void repeated_elementary_pids_preserve_first_definition() {
  for (uint8_t later_type : {0x1b, 0x0f}) {
    Bytes payload{0xe1, 1, 0xf0, 0};
    append_component(payload, 0x101, 0x1b, {0x52, 1, 0x30});
    append_component(payload, 0x101, later_type, {0x52, 1, 0x10});
    append_component(payload, 0x102, 0x0f, {});
    auto s = compatibility_snapshot(section(2, 100, 0, 0, 0, payload));
    CHECK_EQ(view(s).components_state, KIRINO_SI_COMPLETE);
    CHECK_EQ(view(s).services[0].component_count, 2u);
    CHECK_EQ(view(s).services[0].components[0].transport.value.ts.pid, 0x101);
    CHECK_EQ(view(s).services[0].components[0].transport.value.ts.stream_type, 0x1b);
    CHECK_EQ(view(s).services[0].components[0].component_tag, 0x30);
    CHECK_EQ(view(s).services[0].components[1].transport.value.ts.pid, 0x102);
  }
}

void multisection_pmt_repeated_metadata_preserves_tracks() {
  Bytes first{0xe1, 1, 0xf0, 0};
  append_component(first, 0x101, 0x1b, {0x52, 1, 0x30});
  Bytes last{0xe1, 1, 0xf0, 0};
  append_component(last, 0x101, 0x0f, {});
  append_component(last, 0x102, 0x0f, {0x52, 1, 0x30});
  Input input;
  input.add(0, pat());
  input.add(0x100, section(2, 100, 0, 0, 1, first));
  input.add(0x100, section(2, 100, 0, 1, 1, last));
  auto a = analysis();
  feed(a.get(), input);
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).components_state, KIRINO_SI_COMPLETE);
  const auto &service = view(s).services[0];
  CHECK_EQ(service.component_count, 2u);
  CHECK_EQ(service.components[0].transport.value.ts.stream_type, 0x1b);
  CHECK_EQ(service.components[1].transport.value.ts.pid, 0x102);
  CHECK(service.components[0].id.value != service.components[1].id.value);
}

void pat_conflict_test() {
  Input input;
  input.add(0, section(0, 42, 0, 0, 1, {0, 100, 0xe1, 0}));
  input.add(0, section(0, 42, 0, 1, 1, {0, 100, 0xe2, 0}));
  input.pad();
  auto a = analysis();
  feed(a.get(), input);
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).service_count, 0);
  CHECK_EQ(view(s).inventory_state, KIRINO_SI_INVALID);
}

void catalog_tests() {
  canonical_selection_requires_current_ts_proof();
  selection_only_changes_advance_state_revision();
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
    CHECK(view(result).service_details[0].subject.actual);
    CHECK(!view(result).service_details[1].subject.actual);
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
  CHECK_EQ(v.services[0].details.ts.original_network_id, 7);
  CHECK_EQ(v.services[0].transport.value.ts.transport_stream_id, 42);
  CHECK_EQ(v.services[0].transport.value.ts.service_id, 100);
  CHECK_EQ(v.services[0].component_count, 1);
  CHECK_EQ(v.services[0].components[0].transport.value.ts.pid, 0x101);
  CHECK_EQ(v.services[0].components[0].component_tag, 0x30);
  CHECK_EQ(v.event_count, 2);
  CHECK_EQ(v.services[0].transport.kind, KIRINO_TRANSPORT_TS);
  CHECK_EQ(v.services[0].components[0].transport.kind, KIRINO_TRANSPORT_TS);
  CHECK_EQ(v.services[0].components[0].transport.value.ts.service_id, 100u);
  CHECK_EQ(v.service_details[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(v.service_details[0].association.service.value, v.services[0].id.value);
  CHECK_EQ(v.service_details[0].source.value.ts.pid, 0x11);
  CHECK_EQ(v.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(v.events[0].association.service.value, v.services[0].id.value);
  CHECK_EQ(v.events[0].source.value.ts.pid, 0x12);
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
  feed(a.get(), next, uint64_t(i.bytes.size()) + bad.bytes.size());
  auto pending = snapshot(a.get());
  CHECK_EQ(view(pending).events[0].version, 0);
  CHECK_EQ(view(pending).eit_state, KIRINO_SI_PARTIAL);
  Input end;
  end.cc[0x12] = 1;
  end.add(0x12, eit(1, 1));
  feed(a.get(), end, uint64_t(i.bytes.size()) + bad.bytes.size() + next.bytes.size());
  auto updated = snapshot(a.get());
  CHECK_EQ(view(updated).events[0].version, 1);
  CHECK_EQ(view(updated).events[1].version, 1);
  // Repeated valid sections must not grow the retained catalog.
  size_t before = view(updated).retained_bytes;
  uint64_t offset =
      uint64_t(i.bytes.size()) + bad.bytes.size() + next.bytes.size() + end.bytes.size();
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
  CHECK_EQ(view(limited).inventory_state, KIRINO_SI_COMPLETE);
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
