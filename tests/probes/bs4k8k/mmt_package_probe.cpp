// SPDX-License-Identifier: MPL-2.0
#include "../../support/check.hpp"
#include "../../support/mmt_information_fixture.hpp"
#include "../../support/mmt_package_fixture.hpp"
#include <aribtlv/demuxer.hpp>
#include <iostream>
#include <map>
#include <optional>
#include <string_view>

namespace {
using namespace mmt_package_fixture;

struct Sink final : aribtlv::Sink {
  size_t lists = 0, mpts = 0, services = 0, malformed = 0, unsupported = 0, resource_errors = 0;
  bool copy_inventory = true;
  std::optional<aribtlv::PackageListSnapshot> latest;
  std::map<Bytes, aribtlv::storage::Vector<aribtlv::TrackInfo>> inventory;
  std::vector<aribtlv::AccessUnit> units;

  void onService(const aribtlv::ServiceInfo &value) override {
    services += !value.package_id.empty();
  }

  void onTrack(const aribtlv::TrackInfo &) override {}

  void onAccessUnit(aribtlv::AccessUnit &&value) override { units.push_back(std::move(value)); }

  void onError(const aribtlv::Error &value) override {
    malformed += value.code == aribtlv::ErrorCode::MalformedInput;
    unsupported += value.code == aribtlv::ErrorCode::UnsupportedFeature;
    resource_errors += value.code == aribtlv::ErrorCode::ResourceLimit;
  }

  void onPackageListSnapshot(const aribtlv::PackageListSnapshot &value) override {
    latest = value;
    ++lists;
  }

  void onMptSnapshot(const aribtlv::MptSnapshot &value) override {
    ++mpts;
    if (copy_inventory)
      inventory[Bytes(value.package_id.begin(), value.package_id.end())] = value.tracks;
  }
};

aribtlv::Limits limits(aribtlv::CollectionPolicy policy) {
  aribtlv::Limits value;
  value.collection_policy = policy;
  value.collect_application_resources = false;
  return value;
}

void complete_empty_and_scoped_rosters() {
  for (auto policy :
       {aribtlv::CollectionPolicy::Information, aribtlv::CollectionPolicy::Playback}) {
    Sink sink;
    aribtlv::Demuxer parser(sink, limits(policy));
    auto bytes = wire(1, package_list(255, {{101, 0x8000}, {102, 0x8001}}));
    parser.push(bytes.data(), bytes.size());
    CHECK_EQ(sink.lists, 1u);
    CHECK(sink.latest->context == aribtlv::TransportContext{aribtlv::HcfbContext{1}});
    CHECK_EQ(sink.latest->source_packet_id, 0u);
    CHECK_EQ(sink.latest->version, 255u);
    CHECK_EQ(sink.latest->packages.size(), 2u);
    CHECK_EQ(sink.latest->packages[0].package_id.back(), 101u);
    CHECK_EQ(sink.latest->packages[0].packet_id.value(), 0x8000u);
    CHECK_EQ(sink.latest->packages[0].location_bytes.size(), 3u);
    bytes = wire(2, package_list(255, {}));
    parser.push(bytes.data(), bytes.size());
    CHECK_EQ(sink.lists, 1u);
    CHECK_GT(sink.malformed, 0u);
    bytes = wire(3, package_list(0, {}));
    parser.push(bytes.data(), bytes.size());
    CHECK_EQ(sink.lists, 2u);
    CHECK(sink.latest->packages.empty());
    bytes = wire(4, package_list(1, {{103, 0x8002}}), 7);
    parser.push(bytes.data(), bytes.size());
    parser.flush();
    CHECK_EQ(sink.lists, 2u);
  }
}

void malformed_later_entry_has_no_partial_effects() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Information));
  auto message = package_list(1, {{101, 0x8000}, {102, 0x8001}});
  message.resize(21);
  lengths(message);
  auto bytes = wire(1, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(sink.lists, 0u);
  CHECK_EQ(sink.services, 0u);
  CHECK_GT(sink.malformed, 0u);
}

void shared_packet_keeps_distinct_package_memberships() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Playback));
  auto bytes = wire(1, package_list(1, {{101, 0x8000}, {102, 0x8001}}));
  parser.push(bytes.data(), bytes.size());
  bytes = wire(2, video_mpt(101), 0x8000);
  parser.push(bytes.data(), bytes.size());
  bytes = wire(3, video_mpt(102, 0xf300, 90000), 0x8001);
  parser.push(bytes.data(), bytes.size());
  CHECK_EQ(sink.inventory.size(), 2u);
  const auto first = sink.inventory.at({0, 101})[0].track_id;
  const auto second = sink.inventory.at({0, 102})[0].track_id;
  CHECK(first && second && first != second);
  bytes.clear();
  mmt_fixture::append_video_access_unit(bytes, 1);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(sink.units.size(), 2u);
  bool found_first = false, found_second = false;
  for (const auto &unit : sink.units) {
    if (unit.track_id == first) {
      CHECK_EQ(unit.pts.timescale, 180000u);
      found_first = true;
    }
    if (unit.track_id == second) {
      CHECK_EQ(unit.pts.timescale, 90000u);
      found_second = true;
    }
  }
  CHECK(found_first && found_second);
}

void roster_retirement_and_location_change_gate_reacquisition() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Playback));
  const auto send = [&](uint32_t sequence, const Bytes &message, uint16_t packet = 0) {
    const auto bytes = wire(sequence, message, packet);
    parser.push(bytes.data(), bytes.size());
  };
  send(1, package_list(1, {{101, 0x8000}, {102, 0x8001}}));
  send(2, video_mpt(101), 0x8000);
  send(3, video_mpt(102), 0x8001);
  const auto first = sink.inventory.at({0, 101})[0].track_id;
  const auto second = sink.inventory.at({0, 102})[0].track_id;
  send(4, package_list(2, {{102, 0x8001}}));
  CHECK_EQ(sink.latest->removed_track_ids.size(), 1u);
  CHECK_EQ(sink.latest->removed_track_ids[0], first);
  send(5, video_mpt(101), 0x8000);
  CHECK_EQ(sink.mpts, 2u);
  send(6, package_list(3, {{102, 0x8002}}));
  CHECK_EQ(sink.latest->removed_track_ids.size(), 1u);
  CHECK_EQ(sink.latest->removed_track_ids[0], second);
  send(7, video_mpt(102), 0x8001);
  CHECK_EQ(sink.mpts, 2u);
  Bytes media;
  mmt_fixture::append_video_access_unit(media, 1);
  parser.push(media.data(), media.size());
  parser.flush();
  CHECK(sink.units.empty());
  send(8, video_mpt(102), 0x8002);
  CHECK_EQ(sink.mpts, 3u);
  CHECK(sink.inventory.at({0, 102})[0].track_id != second);
  parser.push(media.data(), media.size());
  parser.flush();
  CHECK_EQ(sink.units.size(), 1u);
  CHECK_EQ(sink.units[0].track_id, sink.inventory.at({0, 102})[0].track_id);
  send(9, package_list(4, {}));
  CHECK_EQ(sink.latest->removed_track_ids.size(), 1u);
}

void ignored_delivery_loop_does_not_discard_the_roster() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Information));
  auto message = package_list(1, {{101, 0x8000}});
  message.back() = 1;
  message.insert(message.end(), {0xff, 0xaa, 0x55});
  lengths(message);
  const auto bytes = wire(1, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(sink.lists, 1u);
  CHECK_EQ(sink.latest->packages.size(), 1u);
  CHECK_EQ(sink.unsupported, 0u);
  CHECK_EQ(sink.malformed, 0u);
}

void ambiguous_locations_cannot_replace_the_live_package() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Information));
  auto bytes = wire(1, video_mpt(101));
  parser.push(bytes.data(), bytes.size());
  const auto original = sink.inventory.at({0, 101})[0].track_id;
  auto message = video_mpt(101);
  message[32] = 2;
  message.insert(message.begin() + 36, {0, 0xf3, 0x01});
  lengths(message);
  bytes = wire(2, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(sink.mpts, 1u);
  CHECK_EQ(sink.inventory.at({0, 101})[0].track_id, original);
  CHECK_GT(sink.unsupported, 0u);
}

void repeated_rosters_and_empty_package_churn_are_bounded() {
  for (auto policy :
       {aribtlv::CollectionPolicy::Information, aribtlv::CollectionPolicy::Playback}) {
    auto resource = std::make_shared<mmt_information_fixture::RequestedBytes>();
    {
      Sink sink;
      sink.copy_inventory = false;
      aribtlv::Demuxer parser(sink, limits(policy), resource);
      size_t baseline = 0;
      for (uint16_t i = 0; i < 1000; ++i) {
        auto bytes = wire(2 * i + 1, package_list(uint8_t(i), {{101, 0x8000}}));
        parser.push(bytes.data(), bytes.size());
        bytes = wire(2 * i + 2, video_mpt(101), 0x8000);
        parser.push(bytes.data(), bytes.size());
        if (!i)
          baseline = resource->bytes();
        CHECK_LE(resource->bytes(), baseline + 16 * 1024);
      }
      for (uint16_t i = 0; i < 1000; ++i) {
        auto bytes = wire(2001 + 2 * i, package_list(uint8_t(i), {{uint16_t(1000 + i), 0x8000}}));
        parser.push(bytes.data(), bytes.size());
        bytes = wire(2002 + 2 * i, empty_mpt(uint16_t(1000 + i)), 0x8000);
        parser.push(bytes.data(), bytes.size());
        CHECK_LE(resource->bytes(), baseline + 16 * 1024);
      }
      CHECK_EQ(sink.mpts, 2000u);
      CHECK_EQ(sink.lists, 2000u);
      CHECK_EQ(sink.resource_errors, 0u);
    }
    CHECK_EQ(resource->bytes(), 0u);
  }
}

void package_and_track_caps_are_shared_across_contexts() {
  for (bool package_cap : {true, false}) {
    Sink sink;
    auto config = limits(aribtlv::CollectionPolicy::Information);
    config.max_packages = package_cap ? 1 : 2;
    config.max_packet_states = 1;
    aribtlv::Demuxer parser(sink, config);
    auto message = package_cap ? empty_mpt(101) : video_mpt(101);
    auto bytes = wire(1, message);
    parser.push(bytes.data(), bytes.size());
    CHECK_EQ(sink.mpts, 1u);
    message = package_cap ? empty_mpt(102) : video_mpt(102);
    bytes = wire(2, message);
    bytes[5] = 0x20;
    parser.push(bytes.data(), bytes.size());
    CHECK_EQ(sink.mpts, 1u);
    CHECK_EQ(sink.resource_errors, 1u);
    auto empty = wire(3, package_list(1, {}));
    parser.push(empty.data(), empty.size());
    parser.push(bytes.data(), bytes.size());
    CHECK_EQ(sink.mpts, 2u);
  }
}

void ignored_identifier_values_are_preserved_without_rebinding() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Information));
  auto bytes = wire(1, video_mpt(101));
  parser.push(bytes.data(), bytes.size());
  const auto original = sink.inventory.at({0, 101})[0].track_id;
  auto message = video_mpt(101);
  message[19] = 5;
  message[20] = 0x12;
  bytes = wire(2, message);
  parser.push(bytes.data(), bytes.size());
  const auto &track = sink.inventory.at({0, 101})[0];
  CHECK_EQ(track.track_id, original);
  CHECK_EQ(track.identifier_type, 5u);
  CHECK_EQ(track.asset_id_scheme, 0x12000000u);
  CHECK_EQ(track.package_id.back(), 101u);
  Bytes duplicate(message.begin() + 19, message.end());
  duplicate[0] = 9;
  message[18] = 2;
  message.insert(message.end(), duplicate.begin(), duplicate.end());
  lengths(message);
  bytes = wire(3, message);
  parser.push(bytes.data(), bytes.size());
  CHECK_EQ(sink.inventory.at({0, 101}).size(), 1u);
  CHECK_EQ(sink.inventory.at({0, 101})[0].track_id, original);
  duplicate[6] ^= 1;
  message = video_mpt(101);
  message[18] = 2;
  message.insert(message.end(), duplicate.begin(), duplicate.end());
  lengths(message);
  bytes = wire(4, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(sink.mpts, 3u);
  CHECK_GT(sink.malformed, 0u);
}

void route_change_requires_fresh_media_acquisition() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Playback));
  auto bytes = wire(1, video_mpt(101));
  parser.push(bytes.data(), bytes.size());
  const auto original = sink.inventory.at({0, 101})[0].track_id;
  auto changed = video_mpt(101, 0xf301);
  changed[25] = 0xf3;
  changed[26] = 0;
  bytes = wire(2, changed);
  parser.push(bytes.data(), bytes.size());
  CHECK_EQ(sink.inventory.at({0, 101})[0].track_id, original);
  CHECK_EQ(sink.inventory.at({0, 101})[0].packet_id, 0xf301u);
  Bytes old_media;
  mmt_fixture::append_video_access_unit(old_media, 1);
  parser.push(old_media.data(), old_media.size());
  CHECK(sink.units.empty());
  const auto non_rap = mmt_fixture::tlv_for_mmtp(
      1, mmt_fixture::mmtp_packet(0xf301, 5, 100U << 16U, false,
                                  mmt_fixture::mpu_payload(1, {0, 0, 0, 3, 0x02, 0x01, 0x80})));
  parser.push(non_rap.data(), non_rap.size());
  parser.flush();
  CHECK(sink.units.empty());
  for (size_t offset = 0; offset < old_media.size();) {
    old_media[offset + 9] = 0xf3;
    old_media[offset + 10] = 1;
    offset += 4 + (size_t(old_media[offset + 2]) << 8) + old_media[offset + 3];
  }
  parser.push(old_media.data(), old_media.size());
  parser.flush();
  CHECK_EQ(sink.units.size(), 1u);
  CHECK_EQ(sink.units[0].track_id, original);
}

void changed_configuration_discards_partial_media() {
  Sink sink;
  aribtlv::Demuxer parser(sink, limits(aribtlv::CollectionPolicy::Playback));
  auto bytes = wire(1, video_mpt(101));
  parser.push(bytes.data(), bytes.size());
  const auto original = sink.inventory.at({0, 101})[0].track_id;
  Bytes media;
  mmt_fixture::append_video_access_unit(media, 1);
  size_t partial_end = 0;
  for (size_t i = 0; i < 2; ++i)
    partial_end += 4 + (size_t(media[partial_end + 2]) << 8) + media[partial_end + 3];
  parser.push(media.data(), partial_end);
  bytes = wire(2, video_mpt(101, 0xf300, 90000));
  parser.push(bytes.data(), bytes.size());
  CHECK_EQ(sink.inventory.at({0, 101})[0].track_id, original);
  parser.push(media.data() + partial_end, media.size() - partial_end);
  parser.flush();
  CHECK(sink.units.empty());
  parser.push(media.data(), media.size());
  parser.flush();
  CHECK_EQ(sink.units.size(), 1u);
  CHECK_EQ(sink.units[0].track_id, original);
  CHECK_EQ(sink.units[0].pts.timescale, 90000u);
}
} // namespace

int main(int argc, char **argv) {
  try {
    CHECK_EQ(argc, 2);
    const std::string_view mode(argv[1]);
    if (mode == "roster")
      complete_empty_and_scoped_rosters();
    else if (mode == "atomic")
      malformed_later_entry_has_no_partial_effects();
    else if (mode == "sharing")
      shared_packet_keeps_distinct_package_memberships();
    else if (mode == "retirement")
      roster_retirement_and_location_change_gate_reacquisition();
    else if (mode == "delivery")
      ignored_delivery_loop_does_not_discard_the_roster();
    else if (mode == "locations")
      ambiguous_locations_cannot_replace_the_live_package();
    else if (mode == "bounded")
      repeated_rosters_and_empty_package_churn_are_bounded();
    else if (mode == "global")
      package_and_track_caps_are_shared_across_contexts();
    else if (mode == "identifiers")
      ignored_identifier_values_are_preserved_without_rebinding();
    else if (mode == "route")
      route_change_requires_fresh_media_acquisition();
    else if (mode == "configuration")
      changed_configuration_discards_partial_media();
    else
      return 2;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
