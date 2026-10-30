// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/association.hpp"
#include "mmt/parser.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include <algorithm>
#include <iostream>

namespace {
using namespace kirino::mmt;
using namespace mmt_package_fixture;

struct Feed {
  Budget budget;
  std::shared_ptr<kirino::catalog::Identities> ids =
      std::make_shared<kirino::catalog::Identities>(KirinoSourceID{418});
  Parser parser;
  uint64_t offset = 0;
  uint32_t sequence = 1;

  explicit Feed(Collection mode = Collection::information)
      : parser({{418}, 1}, ids, 1, budget, mode) {}

  void raw(Bytes bytes) {
    const auto end = mmt_fixture::tlv(0xff, {0xff, 0xff});
    bytes.insert(bytes.end(), end.begin(), end.end());
    CHECK_EQ(parser.feed(bytes, offset), KIRINO_OK);
    offset += bytes.size();
  }

  KirinoStatus send(Bytes message, uint16_t packet, uint16_t context, uint8_t address) {
    if (!message.empty() && message[0] == 0x80)
      mmt_information_fixture::seal(message);
    auto bytes = mmt_evidence_fixture::compressed(
        context, 0x60, mmt_fixture::signalling_mmtp(sequence++, 0, message, packet), address);
    const auto end = mmt_fixture::tlv(0xff, {0xff, 0xff});
    bytes.insert(bytes.end(), end.begin(), end.end());
    const auto status = parser.feed(bytes, offset);
    offset += bytes.size();
    return status;
  }
};

void changed_route_revokes_current_proof_without_retiring_identity() {
  Feed input;
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(102), 0x8001, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  const auto track = original->inventory->tracks[0];
  const auto other = original->inventory->tracks[1];
  const auto service = track->data.description.service;
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
  CHECK_EQ(input.send({}, 0, 1, 3), KIRINO_OK);
  const auto rebound = input.parser.information();
  CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
  CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
  CHECK_EQ(rebound->inventory->tracks.size(), 1u);
  CHECK(rebound->inventory->tracks[0] == other);
  CHECK(!rebound->inventory->services[0].mpt_acquired);
  CHECK(rebound->inventory->services[1].mpt_acquired);
  CHECK(rebound->typed_revision > original->typed_revision);
  CHECK_EQ(original->inventory->tracks.size(), 2u);
  CHECK(original->inventory->services[0].mpt_acquired);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 3), KIRINO_OK);
  const auto reacquired = input.parser.information();
  const auto found = std::find_if(
      reacquired->inventory->tracks.begin(), reacquired->inventory->tracks.end(),
      [&](const auto &candidate) { return candidate->data.transport == track->data.transport; });
  CHECK(found != reacquired->inventory->tracks.end());
  CHECK_EQ((*found)->data.description.track.value, track->data.description.track.value);
  CHECK_EQ((*found)->data.description.service.value, service.value);
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
}

void identical_route_is_idempotent_under_pressure_and_failed_rebind_fences_registry() {
  Feed input;
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  const auto original = input.parser.information();
  const auto track = original->inventory->tracks[0];
  auto blocker = input.budget.reserve(StorageKind::catalog,
                                      input.budget.available_bytes(StorageKind::catalog));
  CHECK_EQ(input.send({}, 0, 1, 1), KIRINO_OK);
  CHECK(input.parser.information() == original);
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
  CHECK_EQ(input.send({}, 0, 1, 2), KIRINO_LIMIT);
  CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
  CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
  CHECK_EQ(original->flows[0]->generation, 1u);
  CHECK_EQ(original->inventory->tracks.size(), 1u);
}

Bytes media() {
  Bytes bytes;
  mmt_fixture::append_video_access_unit(bytes, 1);
  for (uint32_t sequence = 1; sequence <= 2; ++sequence) {
    const auto packet = mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(0xf310, sequence, 100U << 16U, true,
                                    mmt_fixture::mpu_payload(1, {0x11, 0x22})));
    bytes.insert(bytes.end(), packet.begin(), packet.end());
  }
  return bytes;
}

void rebind_discards_pending_media_but_first_and_equal_headers_preserve_it() {
  for (const bool known : {false, true}) {
    Feed input(Collection::playback);
    if (known)
      CHECK_EQ(input.send(mmt_fixture::discovery_message(), 0, 1, 1), KIRINO_OK);
    else
      input.raw(mmt_fixture::discovery_stream());
    input.raw(media());
    std::shared_ptr<const Sample> retained;
    CHECK_EQ(input.parser.next(retained), KIRINO_OK);
    CHECK(retained && !retained->payload.empty());
    CHECK_EQ(input.send({}, 0, 1, 1), KIRINO_OK);
    std::shared_ptr<const Sample> next;
    CHECK_EQ(input.parser.next(next), KIRINO_OK);
    CHECK_EQ(input.send({}, 0, 1, 2), KIRINO_OK);
    CHECK_EQ(input.parser.next(next), KIRINO_AGAIN);
    CHECK(!next);
    CHECK(!retained->payload.empty());
    CHECK_EQ(input.send(mmt_fixture::discovery_message(), 0, 1, 2), KIRINO_OK);
    input.raw(media());
    CHECK_EQ(input.parser.next(next), KIRINO_OK);
    CHECK_EQ(next->header.track.value, retained->header.track.value);
  }
}

void fresh_scope_receipts_share_payload_and_equal_receipts_need_no_admission() {
  Feed input;
  CHECK_EQ(input.send(package_list(1, {{101, 0x8000}}), 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  auto present = mmt_fixture::mh_eit_message();
  present[12] = present[17] = 1;
  auto following = present;
  following[11] = 1;
  following.resize(5 + 14 + 4);
  CHECK_EQ(input.send(present, 0xff02, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(following, 0xff02, 1, 1), KIRINO_OK);
  const auto original = input.parser.information();
  CHECK_EQ(original->scope_receipts.size(), 1u);
  CHECK_EQ(original->scope_receipts[0].section_mask, 3u);
  CHECK_EQ(input.send({}, 0, 1, 2), KIRINO_OK);
  const auto rebound = input.parser.information();
  CHECK(rebound->programs[0] == original->programs[0]);
  CHECK_EQ(rebound->scope_receipts[0].route_generation, 1u);
  {
    auto blocker = input.budget.reserve(StorageKind::catalog,
                                        input.budget.available_bytes(StorageKind::catalog));
    CHECK_EQ(input.send(present, 0xff02, 1, 2), KIRINO_OK);
    CHECK(input.parser.information() == rebound);
    CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_STALE);
  }
  CHECK_EQ(input.send(present, 0xff02, 1, 2), KIRINO_OK);
  auto partial = input.parser.information();
  CHECK(partial->programs[0] == original->programs[0]);
  CHECK_EQ(partial->scope_receipts[0].route_generation, 2u);
  CHECK_EQ(partial->scope_receipts[0].section_mask, 1u);
  CHECK_EQ(input.send(following, 0xff02, 1, 2), KIRINO_OK);
  const auto complete = input.parser.information();
  CHECK_EQ(complete->scope_receipts[0].section_mask, 3u);
  CHECK_EQ(input.parser.information_state().events.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK(complete->programs[0] == original->programs[0]);
  auto blocker = input.budget.reserve(StorageKind::catalog,
                                      input.budget.available_bytes(StorageKind::catalog));
  for (size_t i = 0; i < 1000; ++i) {
    CHECK_EQ(input.send(present, 0xff02, 1, 2), KIRINO_OK);
    CHECK_EQ(input.send(following, 0xff02, 1, 2), KIRINO_OK);
    CHECK(input.parser.information() == complete);
  }
}

void optional_mpt_timing_refusal_does_not_remove_current_route_proof() {
  Feed input;
  CHECK_EQ(input.send(package_list(1, {{101, 0x8000}}), 0, 1, 1), KIRINO_OK);
  auto present = mmt_fixture::mh_eit_message();
  present[12] = present[17] = 1;
  auto following = present;
  following[11] = 1;
  following.resize(5 + 14 + 4);
  CHECK_EQ(input.send(present, 0xff02, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(following, 0xff02, 1, 1), KIRINO_OK);
  auto pressure = input.budget.reserve(
      StorageKind::catalog, input.budget.available_bytes(StorageKind::catalog) - 12 * 1024);
  const auto message = video_mpt(101, 0xf300, 180000, 8, 80);
  CHECK_EQ(input.send(message, 0x8000, 1, 1), KIRINO_OK);
  const auto partial = input.parser.information();
  CHECK(partial->inventory->services[0].mpt_acquired);
  CHECK(partial->mpt_evidence.empty());
  CHECK_EQ(input.parser.information_state().mpt_evidence.state, KIRINO_ACQUISITION_PARTIAL);
  const auto &subject = partial->programs[0]->subject;
  const auto version = partial->programs[0]->version;
  CHECK_EQ(associate(*partial, subject.source, subject.service_id, version, 1).state,
           KIRINO_SI_ASSOCIATION_BOUND);
  pressure.reset();
  CHECK_EQ(input.send(message, 0x8000, 1, 1), KIRINO_OK);
  const auto complete = input.parser.information();
  CHECK(complete->inventory == partial->inventory);
  CHECK_EQ(complete->mpt_evidence.size(), 1u);
  CHECK_EQ(complete->typed_revision, partial->typed_revision);
  CHECK_EQ(associate(*complete, subject.source, subject.service_id, version, 1).state,
           KIRINO_SI_ASSOCIATION_BOUND);
}

void foreign_roster_retirement_removes_only_its_own_contribution() {
  Feed input;
  const auto advertised = advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}});
  CHECK_EQ(input.send(advertised, 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  const auto track = original->inventory->tracks[0];
  const auto service = original->inventory->services[0].id.value;
  CHECK_EQ(original->inventory->services.size(), 1u);
  CHECK_EQ(input.send(advertised, 0, 3, 3), KIRINO_OK);
  CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->services.size(), 1u);
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
  CHECK_EQ(input.send(package_list(2, {}), 0, 3, 3), KIRINO_OK);
  const auto retired = input.parser.information();
  CHECK(retired->inventory->services.empty());
  CHECK(retired->inventory->tracks.empty());
  CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
  CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
  const auto restored = advertised_packages(3, {{{0, 101}, foreign_location(2, 2)}});
  CHECK_EQ(input.send(restored, 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->services.size(), 1u);
  CHECK(input.parser.information()->inventory->services[0].id.value != service);
  CHECK_EQ(original->inventory->services[0].id.value, service);
  CHECK_EQ(original->inventory->tracks.size(), 1u);
}

void foreign_retirement_preserves_an_unadvertised_package_on_the_same_packet() {
  Feed input;
  CHECK_EQ(input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0, 1, 1),
           KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(102, 0xf301), 0x8000, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  CHECK_EQ(original->inventory->tracks.size(), 2u);
  const auto other = original->inventory->tracks[1];
  CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
  const auto retired = input.parser.information();
  CHECK_EQ(retired->inventory->services.size(), 1u);
  CHECK(retired->inventory->tracks[0] == other);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(102, 0xf301), 0x8000, 2, 2), KIRINO_OK);
  CHECK(input.parser.information() == retired);
  CHECK_EQ(input.ids->mmt_track(1, other->data.transport).id.value,
           other->data.description.track.value);
}

void source_rebinding_keeps_independent_support_and_waits_for_a_current_roster() {
  Feed input;
  const auto advertisement = advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}});
  CHECK_EQ(input.send(advertisement, 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  CHECK_EQ(input.send(advertisement, 0, 3, 3), KIRINO_OK);
  const auto original = input.parser.information();
  const auto track = original->inventory->tracks[0];
  CHECK_EQ(input.send({}, 0, 1, 4), KIRINO_OK);
  CHECK(input.parser.information()->inventory->tracks[0] == track);
  CHECK_EQ(input.send({}, 0, 3, 5), KIRINO_OK);
  const auto pending = input.parser.information();
  CHECK_EQ(pending->inventory->services.size(), 1u);
  CHECK_EQ(pending->inventory->services[0].id.value, track->data.description.service.value);
  CHECK(pending->inventory->tracks.empty());
  CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
  CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
  CHECK_EQ(input.send(advertisement, 0, 1, 4), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks[0]->data.description.track.value,
           track->data.description.track.value);
  CHECK_EQ(original->inventory->tracks.size(), 1u);
}

void omitted_unresolved_advertisement_cannot_be_bypassed_by_late_binding() {
  Feed input;
  CHECK_EQ(input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0, 1, 1),
           KIRINO_OK);
  CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
  CHECK_EQ(input.send({}, 0, 2, 3), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 3), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
}

void ambiguous_retarget_keeps_the_old_logical_target_until_unique_actual_proof() {
  Feed input;
  CHECK_EQ(input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0, 1, 1),
           KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  const auto service = original->inventory->services[0].id.value;
  CHECK_EQ(input.send({}, 0, 3, 2), KIRINO_OK);
  auto pending = input.parser.information();
  CHECK_EQ(pending->inventory->services.size(), 1u);
  CHECK_EQ(pending->inventory->services[0].id.value, service);
  CHECK(pending->inventory->tracks.empty());
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 3, 2), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->services.size(), 1u);
  CHECK(input.parser.information()->inventory->tracks.empty());
  CHECK_EQ(input.send({}, 0, 2, 6), KIRINO_OK);
  const auto retargeted = input.parser.information();
  CHECK_EQ(retargeted->inventory->services.size(), 1u);
  CHECK((retargeted->inventory->services[0].transport.context) ==
        kirino::mmt::ContextKey{kirino::mmt::HcfbContext{3}});
  CHECK(retargeted->inventory->services[0].id.value != service);
  CHECK_EQ(retargeted->inventory->tracks.size(), 1u);
}

void sixty_four_logical_subjects_do_not_charge_one_slot_per_mpt_and_advertisement() {
  Feed input;
  std::vector<Advertisement> advertisements;
  for (unsigned i = 0; i < 64; ++i)
    advertisements.push_back({{0, uint8_t(i + 1)}, {0, 0x80, uint8_t(i)}});
  CHECK_EQ(input.send(advertised_packages(1, advertisements), 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->services.size(), 64u);
  CHECK_EQ(input.send(video_mpt(1), 0x8000, 1, 1), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->services.size(), 64u);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
}

void last_omission_clears_hidden_candidates_as_well_as_the_published_target() {
  Feed input;
  const auto advertised = advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}});
  CHECK_EQ(input.send(advertised, 0, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  CHECK_EQ(input.send({}, 0, 3, 2), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 3, 2), KIRINO_OK);
  CHECK(input.parser.information()->inventory->tracks.empty());
  CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
  CHECK_EQ(input.send({}, 0, 2, 6), KIRINO_OK);
  CHECK_EQ(input.send(advertised, 0, 1, 1), KIRINO_OK);
  const auto pending = input.parser.information();
  CHECK_EQ(pending->inventory->services.size(), 1u);
  CHECK((pending->inventory->services[0].transport.context) ==
        kirino::mmt::ContextKey{kirino::mmt::HcfbContext{3}});
  CHECK(!pending->inventory->services[0].mpt_acquired);
  CHECK(pending->inventory->tracks.empty());
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 3, 2), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
  CHECK(input.parser.information()->inventory->services[0].id.value !=
        original->inventory->services[0].id.value);
}

void retirement_discards_queued_media_and_preserves_an_independent_package() {
  for (const bool retire : {false, true}) {
    Feed input(Collection::playback);
    CHECK_EQ(input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0, 1, 1),
             KIRINO_OK);
    CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
    CHECK_EQ(input.send(video_mpt(102, 0xf301), 0x8000, 2, 2), KIRINO_OK);
    const auto original = input.parser.information();
    const auto first = original->inventory->tracks[0], second = original->inventory->tracks[1];
    for (const uint16_t packet : {0xf300, 0xf301})
      for (uint32_t i = 0; i < 3; ++i) {
        const Bytes mfu =
            i == 1 ? Bytes{0, 0, 0, 3, 0x02, 0x01, 0x80} : Bytes{0, 0, 0, 2, 0x46, 0x01};
        input.raw(mmt_evidence_fixture::compressed(
            2, 0x61,
            mmt_fixture::mmtp_packet(packet, i + 1, 100U << 16U, i == 0,
                                     mmt_fixture::mpu_payload(1, mfu))));
      }
    if (retire)
      CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(input.parser.next(sample), KIRINO_OK);
    CHECK_EQ(sample->header.track.value, (retire ? second : first)->data.description.track.value);
    if (retire) {
      while (input.parser.next(sample) == KIRINO_OK)
        CHECK_EQ(sample->header.track.value, second->data.description.track.value);
      CHECK_EQ(input.ids->mmt_track(1, first->data.transport).id.value, 0u);
      CHECK_EQ(original->inventory->tracks.size(), 2u);
    }
  }
}

void a_foreign_target_rebind_does_not_turn_a_pending_member_into_standalone_media() {
  Feed input;
  CHECK_EQ(input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0, 1, 1),
           KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  CHECK_EQ(input.send({}, 0, 2, 3), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 3), KIRINO_OK);
  auto pending = input.parser.information();
  CHECK_EQ(pending->inventory->services[0].id.value, original->inventory->services[0].id.value);
  CHECK(pending->inventory->tracks.empty());
  CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 3), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
  CHECK(input.parser.information()->inventory->services[0].id.value !=
        original->inventory->services[0].id.value);
}

void identical_local_advertisements_preserve_other_binding_domains_retirement() {
  Feed input;
  for (const uint8_t domain : {1, 2}) {
    CHECK_EQ(input.send(package_list(1, {{101, 0x8000}}), 0, 1, domain), KIRINO_OK);
    CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, domain), KIRINO_OK);
    CHECK_EQ(input.send(package_list(2, {}), 0, 1, domain), KIRINO_OK);
  }
  CHECK_EQ(input.parser.information()->rosters[0]->retired.size(), 2u);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
}

void first_header_assigns_the_unknown_local_retirement_to_its_actual_domain() {
  Feed input;
  input.raw(wire(1, package_list(1, {{101, 0x8000}})));
  input.raw(wire(2, package_list(2, {})));
  CHECK_EQ(input.parser.information()->rosters[0]->route_generation, 0u);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  CHECK(input.parser.information()->inventory->services.empty());
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 2), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
}

void closed_binding_domains_share_the_unresolved_selector_limit() {
  Feed input;
  for (uint8_t domain = 1; domain <= 64; ++domain) {
    CHECK_EQ(input.send(package_list(1, {{101, 0x8000}}), 0, 1, domain), KIRINO_OK);
    CHECK_EQ(input.send(package_list(2, {}), 0, 1, domain), KIRINO_OK);
  }
  const auto retained = input.parser.information();
  CHECK_EQ(retained->rosters[0]->retired.size(), 64u);
  CHECK_EQ(input.send(package_list(1, {{101, 0x8000}}), 0, 1, 65), KIRINO_LIMIT);
  CHECK_EQ(retained->rosters[0]->retired.size(), 64u);
}

void a_pending_contribution_does_not_replace_another_sources_actual_packet_proof() {
  Feed input;
  CHECK_EQ(input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0, 1, 1),
           KIRINO_OK);
  CHECK_EQ(
      input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2, 0x8001)}}), 0, 3, 3),
      KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  CHECK(original->inventory->services[0].mpt_acquired);
  CHECK_EQ(original->inventory->services[0].mpt_source_packet.value(), 0x8000u);
  CHECK_EQ(input.send(package_list(2, {}), 0, 1, 1), KIRINO_OK);
  const auto pending = input.parser.information();
  CHECK(!pending->inventory->services[0].mpt_acquired);
  CHECK_EQ(pending->inventory->services[0].mpt_source_packet.value(), 0x8001u);
  CHECK(pending->inventory->tracks.empty());
  CHECK_EQ(input.send(video_mpt(101), 0x8001, 2, 2), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks[0]->data.description.track.value,
           original->inventory->tracks[0]->data.description.track.value);
}

void unresolved_retirement_churn_refuses_instead_of_dropping_negative_authority() {
  Feed input;
  for (unsigned i = 0; i < 64; ++i) {
    CHECK_EQ(input.send(advertised_packages(uint8_t(i * 2),
                                            {{{0, uint8_t(i + 1)}, foreign_location(2, 2)}}),
                        0, 1, 1),
             KIRINO_OK);
    CHECK_EQ(input.send(package_list(uint8_t(i * 2 + 1), {}), 0, 1, 1), KIRINO_OK);
  }
  const auto retained = input.parser.information();
  CHECK_EQ(retained->rosters[0]->retired.size(), 64u);
  CHECK_EQ(input.send(advertised_packages(0, {{{0, 65}, foreign_location(2, 2)}}), 0, 1, 1),
           KIRINO_LIMIT);
  CHECK(!input.parser.information());
  CHECK_EQ(retained->rosters[0]->retired.size(), 64u);
  CHECK_EQ(input.parser.reset({{418}, 2}), KIRINO_OK);
  input.offset = 0;
  CHECK_EQ(input.send(video_mpt(65), 0x8000, 2, 2), KIRINO_OK);
  CHECK_EQ(input.parser.information()->inventory->tracks.size(), 1u);
}
} // namespace

int main() {
  try {
    changed_route_revokes_current_proof_without_retiring_identity();
    identical_route_is_idempotent_under_pressure_and_failed_rebind_fences_registry();
    rebind_discards_pending_media_but_first_and_equal_headers_preserve_it();
    fresh_scope_receipts_share_payload_and_equal_receipts_need_no_admission();
    foreign_roster_retirement_removes_only_its_own_contribution();
    foreign_retirement_preserves_an_unadvertised_package_on_the_same_packet();
    source_rebinding_keeps_independent_support_and_waits_for_a_current_roster();
    omitted_unresolved_advertisement_cannot_be_bypassed_by_late_binding();
    ambiguous_retarget_keeps_the_old_logical_target_until_unique_actual_proof();
    sixty_four_logical_subjects_do_not_charge_one_slot_per_mpt_and_advertisement();
    a_pending_contribution_does_not_replace_another_sources_actual_packet_proof();
    last_omission_clears_hidden_candidates_as_well_as_the_published_target();
    retirement_discards_queued_media_and_preserves_an_independent_package();
    a_foreign_target_rebind_does_not_turn_a_pending_member_into_standalone_media();
    identical_local_advertisements_preserve_other_binding_domains_retirement();
    first_header_assigns_the_unknown_local_retirement_to_its_actual_domain();
    closed_binding_domains_share_the_unresolved_selector_limit();
    unresolved_retirement_churn_refuses_instead_of_dropping_negative_authority();
    optional_mpt_timing_refusal_does_not_remove_current_route_proof();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
