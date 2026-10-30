// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/parser.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include <iostream>
#include <string_view>
using namespace kirino::mmt;

namespace {
using Bytes = std::vector<uint8_t>;

Limits information_limits() {
  Limits limits;
  limits.parser.bytes = 256 * 1024;
  limits.catalog.bytes = 1024 * 1024;
  limits.caller_retention.bytes = 4 * 1024 * 1024;
  return limits;
}

Bytes event_section(uint8_t number, uint8_t last, uint8_t version, bool empty = false,
                    uint16_t event = 0x1234) {
  auto message = mmt_fixture::mh_eit_message();
  message[10] = uint8_t(0xc1 | (version << 1));
  message[11] = number;
  message[12] = last;
  message[17] = last;
  if (empty)
    message.resize(5 + 14 + 4);
  else {
    message[19] = uint8_t(event >> 8);
    message[20] = uint8_t(event);
  }
  return message;
}

Bytes service_name(std::string_view name, uint8_t version) {
  auto message = mmt_fixture::mh_sdt_message();
  CHECK_EQ(message.size(), 37u);
  CHECK_EQ(message[21], 0x80);
  CHECK_EQ(message[22], 0x19);
  CHECK(name.size() <= 249);
  message[10] = uint8_t(0xc1 | (version << 1));
  message[19] = uint8_t(0x80 | ((9 + name.size()) >> 8));
  message[20] = uint8_t(9 + name.size());
  message[23] = uint8_t(6 + name.size());
  message[29] = uint8_t(name.size());
  message.resize(30);
  message.insert(message.end(), name.begin(), name.end());
  mmt_fixture::append_u32(message, 0);
  return message;
}

struct Feed {
  Budget budget{information_limits()};
  std::shared_ptr<kirino::catalog::Identities> identities =
      std::make_shared<kirino::catalog::Identities>(KirinoSourceID{300});
  Parser parser{{{300}, 1}, identities, 1, budget, Collection::information};
  uint64_t offset = 0;
  uint32_t sequence = 2;

  explicit Feed(Limits limits = information_limits(),
                Collection collection = Collection::information)
      : budget(limits), parser({{300}, 1}, identities, 1, budget, collection) {
    const auto discovery = mmt_fixture::discovery_stream();
    CHECK_EQ(parser.feed(discovery, 0), KIRINO_OK);
    offset = discovery.size();
  }

  void send(Bytes message, uint16_t packet_id = 0xff02) {
    mmt_information_fixture::seal(message);
    auto wire = mmt_fixture::signalling_tlv(sequence++, 0, message, packet_id);
    raw(std::move(wire));
  }

  void raw(Bytes wire) {
    const auto boundary = mmt_fixture::tlv(0xff, {0xff, 0xff});
    wire.insert(wire.end(), boundary.begin(), boundary.end());
    CHECK_EQ(parser.feed(wire, offset), KIRINO_OK);
    offset += wire.size();
  }

  void pair(uint8_t version, uint16_t event = 0x1234, uint16_t sid = 101,
            bool present_empty = false, bool following_empty = true, uint8_t last = 1) {
    auto present = event_section(0, last, version, present_empty, event);
    auto following = event_section(1, last, version, following_empty, uint16_t(event + 1));
    present[8] = following[8] = uint8_t(sid >> 8);
    present[9] = following[9] = uint8_t(sid);
    send(std::move(present));
    send(std::move(following));
  }
};

void atomic_information_shares_inventory_and_outlives_parser() {
  std::shared_ptr<const Information> retained;
  std::optional<Budget> meter;
  {
    Feed input;
    meter = input.budget;
    const auto initial = input.parser.information();
    CHECK(initial && initial->inventory);
    CHECK_EQ(initial->inventory->tracks.size(), 3u);
    input.send(event_section(0, 1, 3));
    CHECK(input.parser.information() == initial);
    CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_PARTIAL);
    input.send(event_section(1, 1, 3, true));
    auto acquired = input.parser.information();
    CHECK(acquired->inventory == initial->inventory);
    CHECK_EQ(acquired->programs.size(), 1u);
    CHECK(acquired->programs[0]->present && acquired->programs[0]->following);
    CHECK_EQ(acquired->programs[0]->present->event->id, 0x1234);
    input.send(mmt_fixture::mh_sdt_message());
    input.send(mmt_fixture::mh_tot_message());
    retained = input.parser.information();
    CHECK_EQ(retained->descriptions.size(), 1u);
    CHECK_EQ(retained->descriptions[0]->services[0].name.bytes, "BS4");
    CHECK_EQ(retained->descriptions[0]->source.tlv_stream_id, 11u);
    CHECK_EQ(retained->descriptions[0]->source.original_network_id, 4u);
    CHECK_EQ(retained->time_tables.size(), 1u);
    CHECK_EQ(input.parser.information_state().clock_mapping.state, KIRINO_ACQUISITION_UNOBSERVED);
    input.send(mmt_fixture::mh_sdt_message());
    input.send(mmt_fixture::mh_tot_message());
    input.send(event_section(0, 1, 3));
    CHECK(input.parser.information() == retained);
    {
      auto blocker = input.budget.reserve(StorageKind::catalog,
                                          input.budget.available_bytes(StorageKind::catalog));
      input.send(mmt_fixture::mh_sdt_message());
      input.send(mmt_fixture::mh_tot_message());
      input.pair(3);
      input.raw(mmt_fixture::signalling_tlv(input.sequence++, 0, mmt_fixture::discovery_message()));
      CHECK(input.parser.information() == retained);
      const auto state = input.parser.information_state();
      CHECK(!(state.services.reasons & KIRINO_ACQUISITION_REASON_LIMIT));
      CHECK(!(state.events.reasons & KIRINO_ACQUISITION_REASON_LIMIT));
      CHECK(!(state.clock.reasons & KIRINO_ACQUISITION_REASON_LIMIT));
    }
  }
  CHECK_EQ(retained->programs[0]->present->event->title.bytes, "録画された番組");
  CHECK_EQ(meter->usage(StorageKind::parser).bytes, 0u);
  CHECK(meter->usage(StorageKind::catalog).bytes);
  retained.reset();
  CHECK_EQ(meter->usage().bytes, 0u);
}

void partial_conflicting_and_empty_versions_preserve_atomic_publication() {
  Feed input;
  input.pair(3);
  auto old = input.parser.information();
  input.send(event_section(0, 1, 4));
  CHECK(input.parser.information() == old);
  input.send(event_section(0, 1, 4, false, 0x1235));
  CHECK(input.parser.information() == old);
  CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_CONFLICT);
  input.send(event_section(0, 1, 5, true));
  CHECK(input.parser.information() == old);
  input.send(event_section(1, 1, 5, true));
  const auto cleared = input.parser.information();
  CHECK(cleared != old);
  CHECK(!cleared->programs[0]->present->event);
  CHECK(!cleared->programs[0]->following->event);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(old->programs[0]->present->event->id, 0x1234);
}

void optional_information_pressure_recovers_on_the_same_receipt() {
  Feed input;
  input.pair(3);
  const auto old = input.parser.information();
  {
    auto blocker = input.budget.reserve(StorageKind::catalog,
                                        input.budget.available_bytes(StorageKind::catalog));
    input.pair(4, 0x1235);
    CHECK(input.parser.information() == old);
    CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  }
  input.pair(4, 0x1235);
  const auto recovered = input.parser.information();
  CHECK(recovered != old);
  CHECK_EQ(recovered->programs[0]->present->event->id, 0x1235);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
  std::shared_ptr<const Sample> sample;
  CHECK_EQ(input.parser.next(sample), KIRINO_AGAIN);
}

void healthy_replacement_does_not_accumulate_event_history() {
  Feed input;
  size_t baseline = 0;
  for (uint16_t event = 0; event < 1000; ++event) {
    input.pair(uint8_t(event % 32), event);
    auto current = input.parser.information();
    CHECK_EQ(current->programs[0]->present->event->id, event);
    if (!event)
      baseline = input.budget.usage(StorageKind::catalog).bytes;
    CHECK_LE(input.budget.usage(StorageKind::catalog).bytes, baseline + 4096);
  }
}

void event_limit_counts_other_published_services_during_replacement() {
  auto limits = information_limits();
  limits.max_information_events = 1;
  Feed input(limits);
  input.pair(3);
  const auto old = input.parser.information();
  input.send(event_section(0, 1, 4, true));
  input.pair(3, 0x1235, 102);
  CHECK(input.parser.information() == old);
  CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
}

void another_service_receipt_does_not_clear_a_failed_acquisition() {
  Feed input;
  input.pair(3);
  input.pair(3, 0x1235, 102);
  {
    auto blocker = input.budget.reserve(StorageKind::catalog,
                                        input.budget.available_bytes(StorageKind::catalog));
    input.pair(4, 0x1236);
  }
  input.pair(3, 0x1235, 102);
  CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  input.pair(4, 0x1236);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
}

void unrelated_service_tables_do_not_clear_admission_failure() {
  Feed input;
  auto first = mmt_fixture::mh_sdt_message();
  auto other = first;
  other[5] = 0xa0;
  other[9] = 12;
  input.send(first);
  input.send(other);
  first[10] = 0xc9;
  {
    auto blocker = input.budget.reserve(StorageKind::catalog,
                                        input.budget.available_bytes(StorageKind::catalog));
    input.send(first);
  }
  input.send(other);
  CHECK(input.parser.information_state().services.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  input.send(first);
  CHECK_EQ(input.parser.information_state().services.state, KIRINO_ACQUISITION_AVAILABLE);
}

void unrelated_time_tables_do_not_clear_admission_failure() {
  Feed input;
  auto first = mmt_fixture::mh_tot_message();
  input.send(first, 0x8005);
  input.send(first, 0x8006);
  auto changed = first;
  changed[12] = 0x57;
  {
    auto blocker = input.budget.reserve(StorageKind::catalog,
                                        input.budget.available_bytes(StorageKind::catalog));
    input.send(changed, 0x8005);
  }
  input.send(first, 0x8006);
  CHECK(input.parser.information_state().clock.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  input.send(changed, 0x8005);
  CHECK_EQ(input.parser.information_state().clock.state, KIRINO_ACQUISITION_AVAILABLE);
}

void section_limit_counts_other_published_services() {
  auto limits = information_limits();
  limits.max_information_sections = 2;
  Feed input(limits);
  input.pair(3);
  const auto old = input.parser.information();
  input.pair(3, 0x1235, 102);
  CHECK(input.parser.information() == old);
  CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
}

void segment_fields_do_not_change_bs_role_completion() {
  Feed input;
  auto first = event_section(0, 1, 3);
  first[17] = 0;
  input.send(first);
  input.send(event_section(1, 1, 3, true));
  CHECK_EQ(input.parser.information()->programs.size(), 1u);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
}

void higher_section_does_not_supply_missing_following() {
  Feed input;
  auto first = event_section(0, 8, 3);
  first[17] = 0;
  input.send(first);
  input.send(event_section(8, 8, 3, true));
  CHECK_EQ(input.parser.information()->programs.size(), 0u);
  const auto state = input.parser.information_state().events;
  CHECK_EQ(state.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK(state.reasons & KIRINO_ACQUISITION_REASON_INCOMPLETE);
  CHECK(!(state.reasons & KIRINO_ACQUISITION_REASON_CONFLICT));
}

void utf8_is_validated_without_ts_character_decoding() {
  const std::pair<std::string, bool> cases[] = {{"BS4", true},
                                                {"放送", true},
                                                {"😺", true},
                                                {"\xf4\x8f\xbf\xbf", true},
                                                {"\xef\xbb\xbf", false},
                                                {"\xc0\xaf", false},
                                                {"\xed\xa0\x80", false},
                                                {"\xf0\x9f\x98", false},
                                                {"\xf4\x90\x80\x80", false}};
  for (const auto &[name, valid] : cases) {
    Feed input;
    input.send(service_name(name, 3));
    const auto &observed = input.parser.information()->descriptions[0]->services[0].name;
    CHECK_EQ(observed.bytes, name);
    CHECK_EQ(observed.invalid_count == 0, valid);
  }
}

void conflicting_service_versions_and_duplicate_ids_keep_last_good_table() {
  Feed input;
  input.send(service_name("BS4", 3));
  const auto old = input.parser.information();
  input.send(service_name("HD", 3));
  CHECK(input.parser.information() == old);
  CHECK(input.parser.information_state().services.reasons & KIRINO_ACQUISITION_REASON_CONFLICT);
  input.send(service_name("BS4", 3));
  CHECK(input.parser.information_state().services.reasons & KIRINO_ACQUISITION_REASON_CONFLICT);
  input.send(service_name("HD", 4));
  const auto updated = input.parser.information();
  CHECK(updated != old);
  CHECK_EQ(input.parser.information_state().services.state, KIRINO_ACQUISITION_AVAILABLE);
  auto duplicate = service_name("HD", 5);
  const Bytes entry(duplicate.begin() + 16, duplicate.end() - 4);
  duplicate.insert(duplicate.end() - 4, entry.begin(), entry.end());
  input.send(duplicate);
  CHECK(input.parser.information() == updated);
  CHECK(input.parser.information_state().services.reasons & KIRINO_ACQUISITION_REASON_CONFLICT);
  auto empty = service_name("HD", 6);
  empty.resize(5 + 11 + 4);
  input.send(empty);
  CHECK_EQ(input.parser.information()->descriptions[0]->services.size(), 0u);
  CHECK_EQ(input.parser.information_state().services.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(old->descriptions[0]->services[0].name.bytes, "BS4");
}

void future_section_extent_does_not_delay_present_following() {
  for (uint8_t last : {1, 2, 255}) {
    Feed input;
    input.send(event_section(0, last, 3));
    input.send(event_section(1, last, 3, true));
    CHECK_EQ(input.parser.information()->programs.size(), 1u);
    CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
  }
}

void ignored_later_sections_do_not_advance_the_pair_candidate() {
  Feed input;
  const auto initial = input.parser.information();
  input.send(event_section(2, 255, 9));
  CHECK(input.parser.information() == initial);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_UNOBSERVED);
  input.send(event_section(0, 255, 3));
  input.send(event_section(2, 255, 9));
  input.send(event_section(1, 255, 3, true));
  const auto pair = input.parser.information();
  CHECK_EQ(pair->programs.size(), 1u);
  input.send(event_section(8, 255, 11));
  CHECK(input.parser.information() == pair);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
}

void unsupported_pf_shape_does_not_stop_media_extraction() {
  Feed input(information_limits(), Collection::playback);
  input.pair(2);
  const auto old = input.parser.information();
  auto multiple = event_section(0, 1, 3);
  Bytes entry(multiple.begin() + 19, multiple.end() - 4);
  entry[0] = 0x12;
  entry[1] = 0x35;
  multiple.insert(multiple.end() - 4, entry.begin(), entry.end());
  input.send(multiple);
  CHECK(input.parser.information() == old);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_UNSUPPORTED);
  CHECK_EQ(input.parser.information_state().unsupported_program_sections, 1u);
  Bytes video;
  mmt_fixture::append_video_access_unit(video, 1);
  input.raw(std::move(video));
  CHECK_EQ(input.parser.finish(), KIRINO_OK);
  std::shared_ptr<const Sample> sample;
  CHECK_EQ(input.parser.next(sample), KIRINO_OK);
  CHECK_EQ(sample->configuration->data.description.codec, KIRINO_CODEC_HEVC);
}

void missing_empty_and_epoch_states_remain_distinct() {
  Feed input;
  input.send(event_section(0, 0, 3, true));
  CHECK_EQ(input.parser.information()->programs.size(), 0u);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(input.parser.finish(), KIRINO_OK);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_PARTIAL);
  const auto old = input.parser.information();
  CHECK_EQ(input.parser.reset({{300}, 2}), KIRINO_OK);
  CHECK(!input.parser.information());
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_UNOBSERVED);
  CHECK_EQ(old->observation.acquisition_epoch, 1u);
  CHECK_EQ(old->inventory->tracks.size(), 3u);
}

void one_section_quota_does_not_complete_a_pair() {
  auto limits = information_limits();
  limits.max_information_sections = 1;
  Feed input(limits);
  input.pair(3);
  CHECK_EQ(input.parser.information()->programs.size(), 0u);
  CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
}

void optional_subject_churn_preserves_media_and_the_last_good_pair() {
  for (bool large_subject_limit : {false, true}) {
    auto limits = information_limits();
    if (large_subject_limit) {
      limits.max_information_subjects = 4096;
      limits.max_information_sections = limits.max_information_events = 8192;
    }
    Feed input(limits, Collection::playback);
    input.pair(3);
    const auto old = input.parser.information();
    for (uint16_t sid = 1000; sid < 5000; ++sid) {
      auto message = event_section(0, 1, 3);
      message[8] = uint8_t(sid >> 8);
      message[9] = uint8_t(sid);
      input.send(std::move(message));
    }
    CHECK(input.parser.information() == old);
    CHECK(input.parser.information_state().events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
    Bytes video;
    mmt_fixture::append_video_access_unit(video, 1);
    input.raw(std::move(video));
    CHECK_EQ(input.parser.finish(), KIRINO_OK);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(input.parser.next(sample), KIRINO_OK);
    CHECK_EQ(sample->configuration->data.description.codec, KIRINO_CODEC_HEVC);
  }
}

void raw_mpt_timing_is_owned_without_media_or_an_invented_origin() {
  std::shared_ptr<const Information> retained;
  std::optional<Budget> meter;
  {
    Feed input;
    meter = input.budget;
    retained = input.parser.information();
    CHECK_EQ(retained->mpt_evidence.size(), 1u);
    const auto &evidence = *retained->mpt_evidence[0];
    CHECK_EQ(evidence.assets.size(), 3u);
    CHECK_EQ(evidence.service.context, 1u);
    CHECK_EQ(evidence.service.package.back(), 101u);
    CHECK_EQ(evidence.id.value, retained->inventory->services[0].id.value);
    CHECK_EQ(evidence.route_generation, 0u);
    CHECK_EQ(evidence.assets[0].declared_timescale, std::optional<uint32_t>(180000));
    CHECK_EQ(evidence.assets[0].timestamps[0].ntp, 100ULL << 32);
    CHECK_EQ(evidence.assets[0].extended_timestamps[0].pts_offsets[0], 3000u);
    CHECK(!evidence.assets[2].declared_timescale);
    CHECK_EQ(input.parser.information_state().clock.state, KIRINO_ACQUISITION_UNOBSERVED);
    CHECK_EQ(input.parser.information_state().clock_mapping.state, KIRINO_ACQUISITION_UNOBSERVED);
    CHECK_EQ(input.parser.finish(), KIRINO_OK);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(input.parser.next(sample), KIRINO_END);
  }
  CHECK_GT(meter->usage().bytes, 0u);
  CHECK_EQ(retained->mpt_evidence[0]->assets[0].timestamps[0].ntp, 100ULL << 32);
  retained.reset();
  CHECK_EQ(meter->usage().bytes, 0u);
}

void flow_generations_enrich_unknown_routes_and_preserve_equal_receipts() {
  Feed input;
  const auto initial = input.parser.information();
  auto wire = [&](uint8_t address) {
    return mmt_evidence_fixture::compressed(
        1, 0x60,
        mmt_fixture::signalling_mmtp(input.sequence++, 0, mmt_fixture::discovery_message()),
        address);
  };
  input.raw(wire(1));
  const auto known = input.parser.information();
  CHECK_EQ(known->flows.size(), 1u);
  CHECK_EQ(known->flows[0]->flow.ip_version, 6u);
  CHECK_EQ(known->flows[0]->generation, 1u);
  CHECK_EQ(known->mpt_evidence[0]->route_generation, 1u);
  CHECK(known->inventory == initial->inventory);
  CHECK_EQ(known->typed_revision, initial->typed_revision);
  CHECK_GT(known->clock_revision, initial->clock_revision);
  input.raw(wire(1));
  CHECK(input.parser.information() == known);
  input.raw(wire(2));
  const auto changed = input.parser.information();
  CHECK_EQ(changed->flows[0]->generation, 2u);
  CHECK_EQ(changed->flows[0]->flow.source[0], 2u);
  CHECK_EQ(changed->mpt_evidence[0]->route_generation, 2u);
  CHECK_EQ(known->flows[0]->flow.source[0], 1u);
  CHECK_EQ(input.parser.reset({{300}, 2}), KIRINO_OK);
  CHECK(!input.parser.information());
  CHECK_EQ(known->flows[0]->generation, 1u);
}

Bytes ntp_packet(uint8_t timestamp) {
  Bytes ip(96);
  ip[0] = 0x60;
  ip[5] = 56;
  ip[6] = 17;
  ip[8] = 1;
  ip[24] = 0xff;
  ip[41] = ip[43] = 123;
  ip[45] = 56;
  ip[48] = 0x24;
  ip[88] = timestamp;
  return mmt_fixture::tlv(2, ip);
}

void optional_ntp_pressure_keeps_last_good_evidence_and_recovers() {
  Feed input;
  input.raw(ntp_packet(1));
  const auto good = input.parser.information();
  CHECK_EQ(good->ntp.size(), 1u);
  CHECK_EQ(good->ntp[0]->header[40], 1u);
  auto pressure = input.budget.reserve(StorageKind::catalog,
                                       input.budget.available_bytes(StorageKind::catalog));
  input.raw(ntp_packet(1));
  CHECK(input.parser.information() == good);
  input.raw(ntp_packet(2));
  CHECK(input.parser.information() == good);
  CHECK_EQ(input.parser.information_state().ntp_evidence.state, KIRINO_ACQUISITION_STALE);
  CHECK(input.parser.information_state().ntp_evidence.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  pressure.reset();
  input.raw(ntp_packet(2));
  const auto recovered = input.parser.information();
  CHECK_EQ(recovered->ntp[0]->header[40], 2u);
  CHECK_EQ(recovered->typed_revision, good->typed_revision);
  CHECK(recovered->inventory == good->inventory);
  CHECK_EQ(input.parser.information_state().ntp_evidence.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(input.parser.information_state().clock_mapping.state, KIRINO_ACQUISITION_UNOBSERVED);
  CHECK_EQ(good->ntp[0]->header[40], 1u);
}

void mpt_timing_pressure_recovers_without_rebuilding_inventory_and_retires() {
  Feed input;
  const auto good = input.parser.information();
  auto message = mmt_fixture::discovery_message();
  const Bytes timestamp{0, 1, 12, 0, 0, 0, 1, 0, 0, 0, 100, 0, 0, 0, 0};
  const auto found =
      std::search(message.begin(), message.end(), timestamp.begin(), timestamp.end());
  CHECK(found != message.end());
  found[10] = 101;
  const auto send = [&] { input.raw(mmt_fixture::signalling_tlv(input.sequence++, 0, message)); };
  auto pressure = input.budget.reserve(StorageKind::catalog,
                                       input.budget.available_bytes(StorageKind::catalog));
  send();
  CHECK(input.parser.information() == good);
  CHECK_EQ(input.parser.information_state().mpt_evidence.state, KIRINO_ACQUISITION_STALE);
  pressure.reset();
  send();
  const auto recovered = input.parser.information();
  CHECK(recovered->inventory == good->inventory);
  CHECK_EQ(recovered->typed_revision, good->typed_revision);
  CHECK_EQ(recovered->mpt_evidence[0]->assets[0].timestamps[0].ntp, 101ULL << 32);
  CHECK_EQ(good->mpt_evidence[0]->assets[0].timestamps[0].ntp, 100ULL << 32);
  CHECK_EQ(input.parser.information_state().mpt_evidence.state, KIRINO_ACQUISITION_AVAILABLE);
  input.raw(mmt_package_fixture::wire(input.sequence++, mmt_package_fixture::package_list(1, {})));
  CHECK(input.parser.information()->mpt_evidence.empty());
  CHECK_EQ(good->mpt_evidence.size(), 1u);
}

void healthy_ntp_replacement_does_not_accumulate_raw_history() {
  Feed input;
  size_t stable = 0;
  for (unsigned i = 0; i < 1000; ++i) {
    input.raw(ntp_packet(uint8_t(i)));
    if (i == 10)
      stable = input.budget.usage().bytes;
    if (i > 10)
      CHECK_EQ(input.budget.usage().bytes, stable);
    CHECK_EQ(input.parser.information()->ntp.size(), 1u);
  }
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc == 2) {
      const std::string_view selected(argv[1]);
      if (selected == "mpt-evidence")
        raw_mpt_timing_is_owned_without_media_or_an_invented_origin();
      else if (selected == "flow-evidence")
        flow_generations_enrich_unknown_routes_and_preserve_equal_receipts();
      else if (selected == "ntp-evidence")
        optional_ntp_pressure_keeps_last_good_evidence_and_recovers();
      else
        return 2;
      return 0;
    }
    atomic_information_shares_inventory_and_outlives_parser();
    partial_conflicting_and_empty_versions_preserve_atomic_publication();
    optional_information_pressure_recovers_on_the_same_receipt();
    healthy_replacement_does_not_accumulate_event_history();
    event_limit_counts_other_published_services_during_replacement();
    another_service_receipt_does_not_clear_a_failed_acquisition();
    unrelated_service_tables_do_not_clear_admission_failure();
    unrelated_time_tables_do_not_clear_admission_failure();
    section_limit_counts_other_published_services();
    segment_fields_do_not_change_bs_role_completion();
    higher_section_does_not_supply_missing_following();
    utf8_is_validated_without_ts_character_decoding();
    conflicting_service_versions_and_duplicate_ids_keep_last_good_table();
    future_section_extent_does_not_delay_present_following();
    ignored_later_sections_do_not_advance_the_pair_candidate();
    unsupported_pf_shape_does_not_stop_media_extraction();
    missing_empty_and_epoch_states_remain_distinct();
    one_section_quota_does_not_complete_a_pair();
    optional_subject_churn_preserves_media_and_the_last_good_pair();
    raw_mpt_timing_is_owned_without_media_or_an_invented_origin();
    flow_generations_enrich_unknown_routes_and_preserve_equal_receipts();
    optional_ntp_pressure_keeps_last_good_evidence_and_recovers();
    mpt_timing_pressure_recovers_without_rebuilding_inventory_and_retires();
    healthy_ntp_replacement_does_not_accumulate_raw_history();
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
