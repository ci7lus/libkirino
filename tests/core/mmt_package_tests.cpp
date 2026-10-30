// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/parser.hpp"
#include "mmt_package_fixture.hpp"
#include <iostream>

namespace {
using namespace kirino::mmt;
using namespace mmt_package_fixture;

struct Feed {
  Budget budget;
  std::shared_ptr<kirino::catalog::Identities> ids;
  Parser parser;
  uint64_t offset = 0;
  uint32_t sequence = 1;

  explicit Feed(std::shared_ptr<kirino::catalog::Identities> shared = {}, uint64_t owner = 1)
      : ids(shared ? std::move(shared)
                   : std::make_shared<kirino::catalog::Identities>(KirinoSourceID{410})),
        parser({{410}, 1}, ids, owner, budget, Collection::information) {}

  void send(const Bytes &message, uint16_t packet = 0, uint16_t context = 1) {
    auto bytes = wire(sequence++, message, packet);
    bytes[4] = uint8_t(context >> 4);
    bytes[5] = uint8_t(context << 4);
    CHECK_EQ(parser.feed(bytes, offset), KIRINO_OK);
    offset += bytes.size();
  }

  void acquire() {
    send(package_list(1, {{101, 0x8000}, {102, 0x8001}}));
    send(video_mpt(101), 0x8000);
    send(video_mpt(102), 0x8001);
  }
};

void listed_services_wait_for_mpt_and_identical_receipts_allocate_nothing() {
  Feed input;
  input.send(package_list(1, {{101, 0x8000}, {102, 0x8001}}));
  const auto listed = input.parser.information();
  CHECK_EQ(listed->inventory->services.size(), 2u);
  CHECK(listed->inventory->tracks.empty());
  CHECK_EQ(listed->rosters.size(), 1u);
  CHECK_EQ(listed->rosters[0]->packages.size(), 2u);
  for (const auto &service : listed->inventory->services) {
    CHECK(service.id.value);
    CHECK(!service.mpt_acquired);
  }
  input.send(video_mpt(101), 0x8000);
  input.send(video_mpt(102), 0x8001);
  const auto acquired = input.parser.information();
  CHECK_EQ(acquired->inventory->tracks.size(), 2u);
  CHECK_EQ(acquired->inventory->services[0].id.value, listed->inventory->services[0].id.value);
  CHECK(acquired->inventory->services[0].mpt_acquired &&
        acquired->inventory->services[1].mpt_acquired);
  CHECK(acquired->inventory->tracks[0]->data.description.track.value !=
        acquired->inventory->tracks[1]->data.description.track.value);
  {
    auto blocker = input.budget.reserve(StorageKind::catalog,
                                        input.budget.available_bytes(StorageKind::catalog));
    input.send(package_list(1, {{101, 0x8000}, {102, 0x8001}}));
    input.send(video_mpt(101), 0x8000);
    input.send(video_mpt(102), 0x8001);
    CHECK(input.parser.information() == acquired);
  }
  input.send(package_list(2, {{101, 0x8000}, {102, 0x8001}}));
  const auto versioned = input.parser.information();
  CHECK(versioned != acquired);
  CHECK(versioned->inventory == acquired->inventory);
  CHECK_EQ(versioned->rosters[0]->version, 2u);
  CHECK_EQ(acquired->rosters[0]->version, 1u);
}

void retirement_location_changes_and_reappearance_have_distinct_proofs() {
  Feed input;
  input.acquire();
  const auto original = input.parser.information();
  const auto a = original->inventory->tracks[0], b = original->inventory->tracks[1];
  const auto a_service = original->inventory->services[0].id.value;
  const auto b_service = original->inventory->services[1].id.value;
  input.send(package_list(2, {{102, 0x8001}}));
  const auto removed = input.parser.information();
  CHECK_EQ(removed->inventory->services.size(), 1u);
  CHECK_EQ(removed->inventory->tracks.size(), 1u);
  CHECK_EQ(removed->inventory->services[0].id.value, b_service);
  CHECK_EQ(input.ids->mmt_track(1, a->data.transport).id.value, 0u);
  input.send(video_mpt(101), 0x8000);
  CHECK(input.parser.information() == removed);
  input.send(package_list(3, {{102, 0x8002}}));
  const auto pending = input.parser.information();
  CHECK(pending->inventory->tracks.empty());
  CHECK(!pending->inventory->services[0].mpt_acquired);
  CHECK_EQ(pending->inventory->services[0].id.value, b_service);
  CHECK_EQ(pending->inventory->services[0].mpt_source_packet.value(), 0x8002u);
  CHECK_EQ(input.ids->mmt_track(1, b->data.transport).id.value, 0u);
  input.send(video_mpt(102), 0x8001);
  CHECK(input.parser.information() == pending);
  input.send(video_mpt(102), 0x8002);
  CHECK_EQ(input.parser.information()->inventory->tracks[0]->data.description.track.value,
           b->data.description.track.value);
  input.send(package_list(4, {{102, 0x8002}, {101, 0x8000}}));
  CHECK(input.parser.information()->inventory->services[1].id.value != a_service);
  CHECK(!input.parser.information()->inventory->services[1].mpt_acquired);
  input.send(video_mpt(101), 0x8000);
  CHECK(input.parser.information()->inventory->tracks[1]->data.description.track.value !=
        a->data.description.track.value);
  input.send(package_list(5, {}));
  CHECK(input.parser.information()->inventory->services.empty());
  CHECK(input.parser.information()->inventory->tracks.empty());
  CHECK(input.parser.information()->rosters[0]->packages.empty());
  CHECK_EQ(original->inventory->services.size(), 2u);
  CHECK_EQ(original->rosters[0]->packages.size(), 2u);
}

void contexts_and_identifier_provenance_do_not_alias() {
  Feed input;
  input.acquire();
  const auto first = input.parser.information();
  input.send(package_list(1, {{101, 0x8000}}), 0, 2);
  input.send(video_mpt(101), 0x8000, 2);
  const auto other = input.parser.information();
  CHECK_EQ(other->inventory->services.size(), 3u);
  CHECK_EQ(other->inventory->tracks.size(), 3u);
  CHECK(other->inventory->tracks[0]->data.description.track.value !=
        other->inventory->tracks[2]->data.description.track.value);
  input.send(package_list(2, {}), 0, 2);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 2u);
  CHECK(input.parser.information()->inventory->tracks[0] == first->inventory->tracks[0]);
  auto changed = video_mpt(101);
  changed[19] = 5;
  changed[20] = 0x12;
  input.send(changed, 0x8000);
  const auto track = input.parser.information()->inventory->tracks[0];
  CHECK_EQ(track->data.description.track.value,
           first->inventory->tracks[0]->data.description.track.value);
  CHECK_EQ(track->data.description.mmt_asset->identifier_type, 5u);
  CHECK_EQ(track->data.description.mmt_asset->scheme, 0x12000000u);
  CHECK_EQ(first->inventory->tracks[0]->data.description.mmt_asset->scheme, 0u);
}

void roster_owners_outlive_parser_and_reset_discards_authority() {
  std::shared_ptr<const Information> retained;
  std::optional<Budget> meter;
  {
    Feed input;
    meter = input.budget;
    input.acquire();
    retained = input.parser.information();
    CHECK_EQ(input.parser.reset({{410}, 2}), KIRINO_OK);
    CHECK(!input.parser.information());
    input.offset = 0;
    input.send(video_mpt(103), 0x9000);
    CHECK_EQ(input.parser.information()->inventory->services[0].transport.package.back(), 103u);
    CHECK(input.parser.information()->rosters.empty());
  }
  CHECK_EQ(meter->usage(StorageKind::parser).bytes, 0u);
  CHECK_EQ(retained->rosters[0]->observation.acquisition_epoch, 1u);
  CHECK_EQ(retained->rosters[0]->packages[0].bytes[1], 0x80u);
  retained.reset();
  CHECK_EQ(meter->usage().bytes, 0u);
}

void partial_reacquisition_keeps_unobserved_logical_identity_without_old_proof() {
  for (const bool reverse : {false, true})
    for (const bool repeated_reset : {false, true}) {
      Feed input;
      input.send(video_mpt(101), 0x8000);
      input.send(video_mpt(102, 0xf301), 0x8001);
      const auto original = input.parser.information();
      const auto track = original->inventory->tracks[reverse ? 0 : 1];
      const auto service = original->inventory->services[reverse ? 0 : 1].id.value;
      CHECK_EQ(input.parser.reset({{410}, 2}), KIRINO_OK);
      input.offset = 0;
      if (repeated_reset)
        CHECK_EQ(input.parser.reset({{410}, 3}), KIRINO_OK);
      CHECK(!input.parser.information());
      if (reverse)
        input.send(video_mpt(102, 0xf301), 0x8001);
      else
        input.send(video_mpt(101), 0x8000);
      CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
      CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
      if (reverse)
        input.send(video_mpt(101), 0x8000);
      else
        input.send(video_mpt(102, 0xf301), 0x8001);
      const auto current = input.parser.information();
      CHECK_EQ(current->inventory->services[1].id.value, service);
      CHECK_EQ(current->inventory->tracks[1]->data.description.track.value,
               track->data.description.track.value);
      CHECK(current->inventory->tracks[1] != track);
      CHECK_EQ(current->observation.acquisition_epoch, repeated_reset ? 3u : 2u);
      CHECK_EQ(original->inventory->services[reverse ? 0 : 1].id.value, service);
    }
}

void fresh_complete_roster_retires_only_its_own_unreacquired_scope() {
  Feed input;
  input.acquire();
  input.send(video_mpt(103, 0xf302), 0x8002, 2);
  const auto original = input.parser.information();
  const auto removed = original->inventory->tracks[1];
  const auto independent = original->inventory->tracks[2];
  CHECK_EQ(input.parser.reset({{410}, 2}), KIRINO_OK);
  input.offset = 0;
  input.send(package_list(2, {{101, 0x8000}}));
  input.send(video_mpt(101), 0x8000);
  input.send(video_mpt(103, 0xf302), 0x8002, 2);
  CHECK_EQ(input.ids->mmt_track(1, independent->data.transport).id.value,
           independent->data.description.track.value);
  input.send(package_list(3, {{101, 0x8000}, {102, 0x8001}}));
  input.send(video_mpt(102), 0x8001);
  CHECK(input.ids->mmt_track(1, removed->data.transport).id.value !=
        removed->data.description.track.value);
}

void unreacquired_memberships_share_the_subject_limit_and_release_their_owners() {
  std::shared_ptr<const Information> retained;
  std::optional<Budget> meter;
  {
    Feed input;
    meter = input.budget;
    std::vector<Advertisement> advertised;
    for (unsigned i = 0; i < 64; ++i)
      advertised.push_back({{0, uint8_t(i + 1)}, {0, 0x80, uint8_t(i)}});
    input.send(advertised_packages(1, advertised));
    retained = input.parser.information();
    CHECK_EQ(retained->inventory->services.size(), 64u);
    CHECK_EQ(input.parser.reset({{410}, 2}), KIRINO_OK);
    auto bytes = wire(input.sequence++, video_mpt(999), 0x9000);
    bytes[4] = 0;
    bytes[5] = 0x20;
    CHECK_EQ(input.parser.feed(bytes, 0), KIRINO_LIMIT);
    CHECK(!input.parser.information());
    CHECK_EQ(retained->inventory->services.size(), 64u);
  }
  CHECK_EQ(meter->usage(StorageKind::parser).bytes, 0u);
  retained.reset();
  CHECK_EQ(meter->usage().bytes, 0u);
}

void another_observer_retiring_does_not_retire_a_waiting_membership() {
  for (bool new_observation : {false, true}) {
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{410});
    Feed first(ids, 1), second(ids, 2);
    for (auto *input : {&first, &second}) {
      input->send(package_list(1, {{101, 0x8000}}));
      input->send(video_mpt(101), 0x8000);
    }
    const auto retained = first.parser.information();
    const auto track = retained->inventory->tracks[0]->data.description.track.value;
    const auto service = retained->inventory->services[0].id.value;
    if (new_observation) {
      CHECK_EQ(first.parser.reset({{410}, 2}), KIRINO_OK);
      first.offset = 0;
      second.send(package_list(2, {}));
    }
    first.send(package_list(2, {{101, 0x8001}}));
    CHECK_EQ(ids->mmt_track(1, retained->inventory->tracks[0]->data.transport).id.value, 0u);
    second.send(package_list(2, {}));
    first.send(video_mpt(101), 0x8001);
    CHECK_EQ(first.parser.information()->inventory->tracks[0]->data.description.track.value, track);
    CHECK_EQ(first.parser.information()->inventory->services[0].id.value, service);
  }
}
} // namespace

int main() {
  try {
    listed_services_wait_for_mpt_and_identical_receipts_allocate_nothing();
    retirement_location_changes_and_reappearance_have_distinct_proofs();
    contexts_and_identifier_provenance_do_not_alias();
    roster_owners_outlive_parser_and_reset_discards_authority();
    partial_reacquisition_keeps_unobserved_logical_identity_without_old_proof();
    fresh_complete_roster_retires_only_its_own_unreacquired_scope();
    unreacquired_memberships_share_the_subject_limit_and_release_their_owners();
    another_observer_retiring_does_not_retire_a_waiting_membership();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
