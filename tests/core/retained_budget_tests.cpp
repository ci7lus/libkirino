// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "input/input_internal.hpp"
#include "mmt/sample.hpp"
#include "si/si_internal.hpp"
#include "si_fixture.hpp"
#include "storage/retained_budget.hpp"
#include <future>
#include <iostream>

using kirino::storage::RetainedBudget;
using kirino::storage::RetainedLease;

static void lease_transfer_preserves_overlap_and_failure() {
  auto parent = std::make_shared<RetainedBudget>(1000);
  {
    RetainedLease old(parent, 400), replacement(parent, 500);
    auto staged = replacement.split(200);
    CHECK_EQ(parent->usage().bytes, 900u);
    CHECK_EQ(kirino::api::boundary([&] {
               replacement.resize(500);
               return KIRINO_OK;
             }),
             KIRINO_LIMIT);
    CHECK_EQ(replacement.bytes(), 300u);
    CHECK_EQ(parent->usage().bytes, 900u);
    old = std::move(staged);
    CHECK_EQ(parent->usage().bytes, 500u);
    replacement.resize(100);
    CHECK_EQ(parent->usage().bytes, 300u);
  }
  CHECK_EQ(parent->usage().bytes, 0u);
  CHECK_EQ(parent->usage().peak_bytes, 900u);
}

static void analysis_and_mmt_share_one_retained_limit() {
  auto parent = std::make_shared<RetainedBudget>(1000);
  KirinoAnalysisConfig config{};
  config.max_bytes = config.max_parsed_bytes = config.max_snapshot_bytes = 2000;
  config.max_snapshots = 8;
  auto analysis = std::make_shared<kirino::analysis::Budget>(config, parent);
  kirino::mmt::Budget media({}, parent);
  {
    kirino::analysis::Reservation raw(analysis, {200, 300, 500, 0});
    CHECK_EQ(parent->usage().bytes, 500u);
    auto first = media.reserve(kirino::mmt::StorageKind::catalog, 400);
    CHECK_EQ(media.available_bytes(kirino::mmt::StorageKind::sample), 100u);
    CHECK_EQ(kirino::api::boundary([&] {
               auto refused = media.reserve(kirino::mmt::StorageKind::sample, 101);
               return KIRINO_OK;
             }),
             KIRINO_LIMIT);
    CHECK_EQ(media.usage().bytes, 400u);
    CHECK_EQ(parent->usage().bytes, 900u);
    CHECK_EQ(kirino::api::boundary([&] {
               kirino::analysis::Reservation refused(analysis, {0, 0, 101, 1});
               return KIRINO_OK;
             }),
             KIRINO_LIMIT);
    CHECK_EQ(analysis->usage().storage, 500u);
    CHECK_EQ(analysis->usage().handles, 0u);
    first.reset();
    CHECK_EQ(media.available_bytes(kirino::mmt::StorageKind::sample), 500u);
  }
  CHECK_EQ(parent->usage().bytes, 0u);
}

static void child_owners_keep_admission_until_the_last_release() {
  auto parent = std::make_shared<RetainedBudget>(1024);
  std::shared_ptr<const kirino::mmt::Reservation> retained;
  {
    kirino::mmt::Budget child({}, parent);
    retained = child.reserve(kirino::mmt::StorageKind::sample, 1024);
  }
  CHECK_EQ(parent->usage().bytes, 1024u);
  CHECK(!parent->try_acquire(1));
  retained.reset();
  CHECK_EQ(parent->available(), 1024u);
}

static void concurrent_children_cannot_overbook_the_parent() {
  auto parent = std::make_shared<RetainedBudget>(1024);
  auto work = [parent] {
    kirino::mmt::Budget child({}, parent);
    for (size_t i = 0; i < 10000; ++i) {
      const auto status = kirino::api::boundary([&] {
        auto lease = child.reserve(kirino::mmt::StorageKind::sample, 700);
        CHECK(parent->usage().bytes <= 1024);
        return KIRINO_OK;
      });
      CHECK(status == KIRINO_OK || status == KIRINO_LIMIT);
    }
  };
  auto first = std::async(std::launch::async, work);
  auto second = std::async(std::launch::async, work);
  first.get();
  second.get();
  CHECK_EQ(parent->usage().bytes, 0u);
  CHECK(parent->usage().peak_bytes <= 1024);
}

static void identity_updates_admit_overlap_and_preserve_the_old_roster() {
  auto parent = std::make_shared<RetainedBudget>(128 * 1024);
  {
    kirino::catalog::Identities ids({90}, parent);
    ids.attach(1);
    std::array<std::pair<uint16_t, uint16_t>, 1> programs{{{1, 100}}};
    ids.pat(1, 1, programs);
    const auto first = ids.service(1, {1, 1}).value;
    CHECK(first);
    CHECK_EQ(ids.begin_mmt_observation(1, {{90}, 1}), KIRINO_OK);
    kirino::catalog::MMTServiceKey service{kirino::mmt::HcfbContext{1}, {0, 1}};
    kirino::catalog::MMTTrackKey track{service, {0, 2}};
    kirino::catalog::MMTDesiredService acquired{
        service, kirino::catalog::MMTMptProof{std::span(&track, 1), 10}};
    const kirino::catalog::MMTDesiredService no_tracks{service,
                                                       kirino::catalog::MMTMptProof{{}, 20}};
    std::unique_ptr<kirino::catalog::Identities::PreparedMMTInventory> prepared;
    CHECK_EQ(ids.prepare_mmt_inventory(1, {{90}, 1}, std::span(&acquired, 1), prepared), KIRINO_OK);
    prepared->commit();
    prepared.reset();
    const auto old = ids.mmt_track(1, track).id.value;
    const auto bytes = parent->usage().bytes;
    {
      RetainedLease blocker(parent, parent->available());
      programs[0].first = 2;
      CHECK_EQ(kirino::api::boundary([&] {
                 ids.pat(1, 1, programs);
                 return KIRINO_OK;
               }),
               KIRINO_LIMIT);
      CHECK_EQ(ids.prepare_mmt_inventory(1, {{90}, 1}, std::span(&no_tracks, 1), prepared),
               KIRINO_LIMIT);
      CHECK(!prepared);
      CHECK_EQ(ids.prepare_mmt_inventory(1, {{90}, 1}, {}, prepared), KIRINO_LIMIT);
      CHECK(!prepared);
      CHECK_EQ(ids.service(1, {1, 1}).value, first);
      CHECK_EQ(ids.service(1, {1, 2}).value, 0u);
      CHECK_EQ(ids.mmt_track(1, track).id.value, old);
      CHECK_EQ(ids.mmt_track(1, track).offset, 10u);
    }
    CHECK_EQ(parent->usage().bytes, bytes);
    ids.pat(1, 1, programs);
    CHECK(ids.service(1, {1, 2}).value);
    CHECK_EQ(ids.prepare_mmt_inventory(1, {{90}, 1}, std::span(&no_tracks, 1), prepared),
             KIRINO_OK);
    prepared->commit();
    prepared.reset();
    CHECK_EQ(ids.mmt_track(1, track).id.value, 0u);
    ids.detach(1);
    CHECK(parent->usage().bytes < bytes);
  }
  CHECK_EQ(parent->usage().bytes, 0u);
}

static void request_created_identity_keeps_its_own_parent() {
  auto parent = std::make_shared<RetainedBudget>(8192);
  KirinoSourceIdentity *identity = nullptr;
  CHECK_EQ(kirino::create_source_identity(parent, &identity), KIRINO_OK);
  CHECK(identity);
  auto registry = identity->catalog;
  kirino_source_identity_release(identity);
  CHECK(parent->usage().bytes);
  registry->attach(1);
  registry.reset();
  CHECK_EQ(parent->usage().bytes, 0u);
  RetainedLease full(parent, parent->available());
  CHECK_EQ(kirino::create_source_identity(parent, &identity), KIRINO_LIMIT);
  CHECK(!identity);
}

static void si_storage_stays_charged_through_owner_destruction() {
  auto parent = std::make_shared<RetainedBudget>(8192);
  KirinoAnalysisConfig config{};
  config.max_bytes = config.max_parsed_bytes = config.max_snapshot_bytes = 8192;
  config.max_snapshots = 8;
  auto budget = std::make_shared<kirino::analysis::Budget>(config, parent);
  auto check_root = [&]<class Root>() {
    size_t retained_at_release = 0;
    {
      Root root;
      root.owners.emplace_back(new kirino::analysis::SectionData, [&](const auto *section) {
        retained_at_release = parent->usage().bytes;
        delete section;
      });
      root.account(budget);
    }
    CHECK(retained_at_release);
    CHECK_EQ(parent->usage().bytes, 0u);
  };
  check_root.operator()<kirino::analysis::Content>();
  check_root.operator()<kirino::analysis::Roster>();
  size_t retained_at_release = 0;
  {
    KirinoSISnapshot snapshot;
    snapshot.content = std::shared_ptr<const kirino::analysis::Content>(
        new kirino::analysis::Content, [&](const auto *content) {
          retained_at_release = parent->usage().bytes;
          delete content;
        });
    snapshot.reservation = std::make_unique<kirino::analysis::Reservation>(
        budget, kirino::analysis::Usage{0, 0, sizeof(snapshot) + 64, 1});
  }
  CHECK(retained_at_release);
  CHECK_EQ(parent->usage().bytes, 0u);
}

static void continuous_analysis_survives_identity_storage_pressure() {
  auto source_budget = std::make_shared<RetainedBudget>(128 * 1024);
  KirinoSourceIdentity *identity = nullptr;
  CHECK_EQ(kirino::create_source_identity(source_budget, &identity), KIRINO_OK);
  KirinoAnalysisConfig config{};
  config.identity = identity;
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto analysis = si_test::analysis(&config);
  kirino_source_identity_release(identity);
  si_test::Input initial;
  initial.add(0, si_test::pat());
  initial.add(0x100, si_test::pmt());
  initial.pad();
  si_test::feed(analysis.get(), initial);
  {
    RetainedLease blocker(source_budget, source_budget->available());
    si_test::Input next;
    next.cc[0] = 1;
    next.add(0, si_test::pat(1));
    si_test::feed(analysis.get(), next, initial.bytes.size());
    KirinoAcquisitionSummary state{};
    CHECK_EQ(kirino_analysis_query(analysis.get(), &state), KIRINO_OK);
    CHECK(!state.finished);
    CHECK_EQ(state.terminal_status, KIRINO_OK);
    CHECK(state.inventory.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  }
  si_test::Input retry;
  retry.cc[0] = 2;
  retry.add(0, si_test::pat(1));
  si_test::feed(analysis.get(), retry, uint64_t(initial.bytes.size()) + 188);
  KirinoAcquisitionSummary state{};
  CHECK_EQ(kirino_analysis_query(analysis.get(), &state), KIRINO_OK);
  CHECK(!state.finished);
  CHECK_EQ(state.inventory.state, KIRINO_ACQUISITION_AVAILABLE);
}

int main() {
  try {
    lease_transfer_preserves_overlap_and_failure();
    analysis_and_mmt_share_one_retained_limit();
    child_owners_keep_admission_until_the_last_release();
    concurrent_children_cannot_overbook_the_parent();
    identity_updates_admit_overlap_and_preserve_the_old_roster();
    request_created_identity_keeps_its_own_parent();
    si_storage_stays_charged_through_owner_destruction();
    continuous_analysis_survives_identity_storage_pressure();
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
