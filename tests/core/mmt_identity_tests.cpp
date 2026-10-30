// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "catalog/mmt_identity.hpp"
#include "check.hpp"
#include "failing_new.hpp"
#include "si/detail/section_assembler.hpp"
#include <array>
#include <iostream>
using kirino::catalog::Identities;
using kirino::catalog::MMTPackageObservation;
using kirino::catalog::MMTServiceKey;
using kirino::catalog::MMTTrackAcquisition;
using kirino::catalog::MMTTrackKey;

static void logical_scope_is_not_a_transport_number() {
  Identities ids({11});
  ids.attach(1);
  ids.attach(2);
  std::array<std::pair<uint16_t, uint16_t>, 1> programs{{{42, 100}}};
  ids.pat(1, 7, programs);
  kirino::broadcast::ProgramMapComponent component{};
  component.elementary_pid = 42;
  component.stream_type = 0x24;
  ids.pmt(1, 7, 42, std::span(&component, 1), 0);
  const auto ts = ids.track(1, {{7, 42}, 42, 0x24}).id;
  CHECK(ts.value);
  const KirinoObservationID observation{{11}, 1};
  CHECK_EQ(ids.begin_mmt_observation(2, observation), KIRINO_OK);
  const std::array<MMTServiceKey, 3> services{{{7, {0, 42}}, {8, {0, 42}}, {7, {0, 42, 0}}}};
  std::array<uint64_t, 3> values{};
  for (size_t i = 0; i < services.size(); ++i) {
    MMTTrackKey track{services[i], {0, 42}};
    CHECK_EQ(ids.mpt(2, observation, services[i], std::span(&track, 1), 10), KIRINO_OK);
    values[i] = ids.mmt_track(2, track).id.value;
    CHECK(values[i]);
    CHECK(values[i] != ts.value);
  }
  CHECK(values[0] != values[1]);
  CHECK(values[0] != values[2]);
  CHECK(values[1] != values[2]);
  Identities other({12});
  other.attach(2);
  CHECK_EQ(other.begin_mmt_observation(2, {{12}, 1}), KIRINO_OK);
  MMTTrackKey track{services[0], {0, 42}};
  CHECK_EQ(other.mpt(2, {{12}, 1}, services[0], std::span(&track, 1), 10), KIRINO_OK);
  CHECK_EQ(other.mmt_track(2, track).id.source.value, 12u);
  CHECK_EQ(ids.mmt_track(2, track).id.source.value, 11u);
}

static void fresh_mpt_removal_starts_a_new_incarnation() {
  Identities ids({21});
  ids.attach(1);
  MMTServiceKey service{1, {1}};
  MMTTrackKey track{service, {2}};
  KirinoObservationID first{{21}, 1}, next{{21}, 2};
  CHECK_EQ(ids.begin_mmt_observation(1, first), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, first, service, std::span(&track, 1), 10), KIRINO_OK);
  const auto old = ids.mmt_track(1, track).id;
  CHECK_EQ(ids.begin_mmt_observation(1, next), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, next, service, {}, 20), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, next, service, std::span(&track, 1), 30), KIRINO_OK);
  CHECK(ids.mmt_track(1, track).id.value != old.value);
}

static void seek_rebinds_eligibility_without_losing_selection() {
  Identities ids({13});
  ids.attach(1);
  ids.attach(2);
  MMTServiceKey service{1, {0, 1}};
  MMTTrackKey track{service, {0, 7}};
  KirinoObservationID first{{13}, 1}, next{{13}, 2};
  CHECK_EQ(ids.begin_mmt_observation(1, first), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, first, service, std::span(&track, 1), 100), KIRINO_OK);
  const auto selected = ids.mmt_track(1, track).id;
  const auto service_id = ids.mmt_service(1, service);
  CHECK_EQ(ids.begin_mmt_observation(2, next), KIRINO_OK);
  CHECK_EQ(ids.mpt(2, next, service, std::span(&track, 1), 200), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(2, track).id.value, selected.value);
  CHECK_EQ(ids.mmt_track(2, track).offset, 200u);
  CHECK_EQ(ids.begin_mmt_observation(1, next), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, track).id.value, 0u);
  CHECK_EQ(ids.mmt_service(1, service).value, 0u);
  CHECK_EQ(ids.mmt_track(2, track).id.value, selected.value);
  CHECK_EQ(ids.begin_mmt_observation(1, next), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, next, service, std::span(&track, 1), 300), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, track).id.value, selected.value);
  CHECK_EQ(ids.mmt_service(1, service).value, service_id.value);
  CHECK_EQ(ids.mpt(1, first, service, {}, 400), KIRINO_CANCELLED);
  CHECK_EQ(ids.mmt_track(1, track).id.value, selected.value);
  CHECK_EQ(ids.mmt_track(1, track).offset, 300u);
  CHECK_EQ(ids.mmt_track(2, track).offset, 200u);
  CHECK_EQ(ids.begin_mmt_observation(1, first), KIRINO_CANCELLED);
  CHECK_EQ(ids.mpt(1, {{99}, 2}, service, {}, 500), KIRINO_INVALID_DATA);
  CHECK_EQ(ids.mmt_track(1, track).id.value, selected.value);
  CHECK_EQ(ids.package_list(1, next, 1, {}, 0), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, track).id.value, 0u);
  CHECK_EQ(ids.mmt_track(2, track).id.value, selected.value);
  CHECK_EQ(ids.package_list(2, next, 1, {}, 0), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, next, service, std::span(&track, 1), 600), KIRINO_OK);
  CHECK(ids.mmt_track(1, track).id.value != selected.value);
}

static void oversized_and_inconsistent_updates_are_atomic() {
  Identities ids({14});
  ids.attach(1);
  const KirinoObservationID observation{{14}, 1};
  CHECK_EQ(ids.begin_mmt_observation(1, observation), KIRINO_OK);
  MMTServiceKey service{1, {1}};
  MMTTrackKey track{service, {2}};
  CHECK_EQ(ids.mpt(1, observation, service, std::span(&track, 1), 1), KIRINO_OK);
  const auto before = ids.mmt_track(1, track).id.value;
  MMTTrackKey foreign{{2, {1}}, {2}};
  CHECK_EQ(ids.mpt(1, observation, service, std::span(&foreign, 1), 2), KIRINO_INVALID_DATA);
  MMTTrackKey huge{service, std::vector<uint8_t>(1025, 0)};
  CHECK_EQ(ids.mpt(1, observation, service, std::span(&huge, 1), 3), KIRINO_LIMIT);
  CHECK_EQ(ids.mmt_track(1, track).id.value, before);
  CHECK_EQ(ids.mmt_track(1, track).offset, 1u);
  std::vector<MMTTrackKey> too_many;
  for (unsigned i = 0; i < 257; ++i)
    too_many.push_back({service, {uint8_t(i >> 8), uint8_t(i)}});
  CHECK_EQ(ids.mpt(1, observation, service, too_many, 4), KIRINO_LIMIT);
  CHECK_EQ(ids.mmt_track(1, track).id.value, before);
  CHECK_EQ(ids.mmt_track(1, track).offset, 1u);
}

static void transport_entry_and_retained_name_limits_are_shared() {
  Identities ids({15});
  ids.attach(1);
  std::array<std::pair<uint16_t, uint16_t>, 1> programs{{{1, 100}}};
  ids.pat(1, 1, programs);
  kirino::broadcast::ProgramMapComponent component{};
  component.elementary_pid = 1;
  component.stream_type = 0x24;
  ids.pmt(1, 1, 1, std::span(&component, 1), 0);
  const KirinoObservationID observation{{15}, 1};
  CHECK_EQ(ids.begin_mmt_observation(1, observation), KIRINO_OK);
  MMTServiceKey service{1, {1}};
  std::vector<MMTTrackKey> tracks;
  for (unsigned i = 0; i < 256; ++i)
    tracks.push_back({service, {uint8_t(i >> 8), uint8_t(i)}});
  CHECK_EQ(ids.mpt(1, observation, service, tracks, 1), KIRINO_LIMIT);
  CHECK_EQ(ids.mmt_service(1, service).value, 0u);
  CHECK(ids.track(1, {{1, 1}, 1, 0x24}).id.value);

  Identities names({16});
  tracks.clear();
  for (unsigned i = 0; i < 256; ++i) {
    std::vector<uint8_t> asset(1023, 0);
    asset[0] = uint8_t(i);
    tracks.push_back({service, std::move(asset)});
  }
  size_t admitted = 0;
  bool refused = false;
  uint64_t identity = 0;
  for (uint64_t owner = 1; owner <= 16; ++owner) {
    names.attach(owner);
    CHECK_EQ(names.begin_mmt_observation(owner, {{16}, owner}), KIRINO_OK);
    const auto status = names.mpt(owner, {{16}, owner}, service, tracks, owner);
    if (status == KIRINO_LIMIT) {
      CHECK_EQ(names.mmt_service(owner, service).value, 0u);
      CHECK_EQ(names.mmt_track(1, tracks[0]).id.value, identity);
      refused = true;
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    identity = names.mmt_track(owner, tracks[0]).id.value;
    CHECK(identity);
    ++admitted;
  }
  CHECK(admitted);
  CHECK(refused);
}

static void allocation_failure_does_not_publish_a_partial_roster() {
  auto parent = std::make_shared<kirino::storage::RetainedBudget>(128 * 1024);
  Identities ids({17}, parent);
  ids.attach(1);
  const KirinoObservationID observation{{17}, 1};
  CHECK_EQ(ids.begin_mmt_observation(1, observation), KIRINO_OK);
  MMTServiceKey service{1, std::vector<uint8_t>(13, 3)};
  MMTTrackKey track{service, {4}};
  CHECK_EQ(ids.mpt(1, observation, service, std::span(&track, 1), 10), KIRINO_OK);
  const auto before = ids.mmt_track(1, track).id.value;
  const auto retained = parent->usage().bytes;
  allocation_failure::arm(13);
  const auto status = ids.mpt(1, observation, service, {}, 20);
  allocation_failure::next_size = 0;
  CHECK_EQ(status, KIRINO_NO_MEMORY);
  CHECK(allocation_failure::match_count.load());
  CHECK_EQ(ids.mmt_track(1, track).id.value, before);
  CHECK_EQ(ids.mmt_track(1, track).offset, 10u);
  CHECK_EQ(parent->usage().bytes, retained);
  CHECK_EQ(ids.mpt(1, observation, service, {}, 30), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, track).id.value, 0u);
}

static void package_rosters_retire_only_their_scoped_memberships() {
  Identities ids({31});
  ids.attach(1);
  ids.attach(2);
  const KirinoObservationID observation{{31}, 1};
  CHECK_EQ(ids.begin_mmt_observation(1, observation), KIRINO_OK);
  CHECK_EQ(ids.begin_mmt_observation(2, observation), KIRINO_OK);
  const MMTServiceKey a{7, {0, 101}}, b{7, {0, 102}}, c{8, {0, 103}};
  const MMTTrackKey ta{a, {1}}, tb{b, {1}}, tc{c, {1}};
  CHECK_EQ(ids.mpt(1, observation, a, std::span(&ta, 1), 10), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, observation, b, std::span(&tb, 1), 20), KIRINO_OK);
  CHECK_EQ(ids.mpt(1, observation, c, std::span(&tc, 1), 30), KIRINO_OK);
  CHECK_EQ(ids.mpt(2, observation, a, std::span(&ta, 1), 35), KIRINO_OK);
  const auto a_id = ids.mmt_service(1, a).value, ta_id = ids.mmt_track(1, ta).id.value;
  const auto tb_id = ids.mmt_track(1, tb).id.value, tc_id = ids.mmt_track(1, tc).id.value;
  const std::array<MMTPackageObservation, 2> changed{
      {{a, MMTTrackAcquisition::await_mpt}, {b, MMTTrackAcquisition::preserve}}};
  CHECK_EQ(ids.package_list(1, observation, 7, changed, 40), KIRINO_OK);
  CHECK_EQ(ids.mmt_service(1, a).value, a_id);
  CHECK_EQ(ids.mmt_track(1, ta).id.value, 0u);
  CHECK_EQ(ids.mmt_track(2, ta).id.value, ta_id);
  CHECK_EQ(ids.mmt_track(1, tb).id.value, tb_id);
  CHECK_EQ(ids.mmt_track(1, tb).offset, 20u);
  CHECK_EQ(ids.mmt_track(1, tc).id.value, tc_id);
  CHECK_EQ(ids.mpt(1, observation, a, std::span(&ta, 1), 50), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, ta).id.value, ta_id);
  const std::array<MMTPackageObservation, 1> only_b{{{b, MMTTrackAcquisition::preserve}}};
  CHECK_EQ(ids.package_list(1, observation, 7, only_b, 60), KIRINO_OK);
  CHECK_EQ(ids.mmt_service(1, a).value, 0u);
  CHECK_EQ(ids.mmt_track(2, ta).id.value, ta_id);
  CHECK_EQ(ids.package_list(1, observation, 8, only_b, 65), KIRINO_INVALID_DATA);
  CHECK_EQ(ids.mmt_track(1, tc).id.value, tc_id);
  CHECK_EQ(ids.package_list(1, observation, 8, {}, 70), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, tc).id.value, 0u);
  CHECK_EQ(ids.package_list(2, observation, 7, {}, 75), KIRINO_OK);
  const MMTPackageObservation listed{a, MMTTrackAcquisition::await_mpt};
  CHECK_EQ(ids.package_list(1, observation, 7, std::span(&listed, 1), 80), KIRINO_OK);
  CHECK(ids.mmt_service(1, a).value != a_id);
  CHECK_EQ(ids.mmt_track(1, ta).id.value, 0u);
  CHECK_EQ(ids.mpt(1, observation, a, std::span(&ta, 1), 90), KIRINO_OK);
  CHECK(ids.mmt_track(1, ta).id.value != ta_id);
  CHECK_EQ(ids.begin_mmt_observation(1, {{31}, 2}), KIRINO_OK);
  CHECK_EQ(ids.package_list(1, observation, 7, std::span(&listed, 1), 100), KIRINO_CANCELLED);
  const MMTPackageObservation preserve{a, MMTTrackAcquisition::preserve};
  CHECK_EQ(ids.package_list(1, {{31}, 2}, 7, std::span(&preserve, 1), 110), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, ta).id.value, 0u);
}

static void package_roster_refusal_preserves_proofs_and_parent_admission() {
  auto parent = std::make_shared<kirino::storage::RetainedBudget>(128 * 1024);
  {
    Identities ids({32}, parent);
    ids.attach(1);
    const KirinoObservationID observation{{32}, 1};
    CHECK_EQ(ids.begin_mmt_observation(1, observation), KIRINO_OK);
    const MMTServiceKey service{7, std::vector<uint8_t>(13, 1)};
    const MMTTrackKey track{service, {2}};
    CHECK_EQ(ids.mpt(1, observation, service, std::span(&track, 1), 10), KIRINO_OK);
    const auto before = ids.mmt_track(1, track).id.value;
    const auto retained = parent->usage().bytes;
    {
      kirino::storage::RetainedLease blocker(parent, parent->available());
      CHECK_EQ(ids.package_list(1, observation, 7, {}, 20), KIRINO_LIMIT);
      CHECK_EQ(ids.mmt_track(1, track).id.value, before);
      CHECK_EQ(ids.mmt_track(1, track).offset, 10u);
    }
    CHECK_EQ(parent->usage().bytes, retained);
    allocation_failure::arm(13);
    const auto failed = ids.package_list(1, observation, 7, {}, 30);
    allocation_failure::next_size = 0;
    CHECK_EQ(failed, KIRINO_NO_MEMORY);
    CHECK(allocation_failure::match_count.load());
    CHECK_EQ(parent->usage().bytes, retained);
    CHECK_EQ(ids.mmt_track(1, track).id.value, before);
    CHECK_EQ(ids.package_list(1, observation, 7, {}, 40), KIRINO_OK);
    CHECK_EQ(ids.mmt_track(1, track).id.value, 0u);
  }
  CHECK_EQ(parent->usage().bytes, 0u);
}

static void waiting_memberships_cannot_be_evicted_as_unowned_cache() {
  Identities ids({33});
  ids.attach(1);
  ids.attach(2);
  const KirinoObservationID observation{{33}, 1};
  CHECK_EQ(ids.begin_mmt_observation(1, observation), KIRINO_OK);
  CHECK_EQ(ids.begin_mmt_observation(2, observation), KIRINO_OK);
  const MMTServiceKey a{1, {0, 101}}, b{1, {0, 102}};
  const MMTTrackKey track{a, {1}};
  CHECK_EQ(ids.mpt(1, observation, a, std::span(&track, 1), 10), KIRINO_OK);
  const auto original = ids.mmt_track(1, track).id.value;
  const MMTPackageObservation waiting{a, MMTTrackAcquisition::await_mpt};
  CHECK_EQ(ids.package_list(1, observation, 1, std::span(&waiting, 1), 20), KIRINO_OK);
  std::vector<MMTTrackKey> other;
  for (unsigned i = 0; i < 255; ++i)
    other.push_back({b, {uint8_t(i >> 8), uint8_t(i)}});
  CHECK_EQ(ids.mpt(2, observation, b, other, 30), KIRINO_OK);
  other.push_back({b, {1, 0}});
  CHECK_EQ(ids.mpt(2, observation, b, other, 40), KIRINO_LIMIT);
  CHECK_EQ(ids.mpt(1, observation, a, std::span(&track, 1), 50), KIRINO_OK);
  CHECK_EQ(ids.mmt_track(1, track).id.value, original);
}

int main() {
  try {
    logical_scope_is_not_a_transport_number();
    fresh_mpt_removal_starts_a_new_incarnation();
    seek_rebinds_eligibility_without_losing_selection();
    oversized_and_inconsistent_updates_are_atomic();
    transport_entry_and_retained_name_limits_are_shared();
    allocation_failure_does_not_publish_a_partial_roster();
    package_rosters_retire_only_their_scoped_memberships();
    package_roster_refusal_preserves_proofs_and_parent_admission();
    waiting_memberships_cannot_be_evicted_as_unowned_cache();
    std::cout << "PASS mmt_identity_scope\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
