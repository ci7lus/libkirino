// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "check.hpp"
#include "failing_new.hpp"
#include "mmt/storage.hpp"
#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <memory_resource>

using namespace kirino::mmt;

static void refused(auto operation) {
  CHECK_EQ(kirino::api::boundary([&] {
             operation();
             return KIRINO_OK;
           }),
           KIRINO_LIMIT);
}

static void unchanged(const Usage &before, const Usage &after) {
  CHECK_EQ(before.bytes, after.bytes);
  CHECK_EQ(before.objects, after.objects);
}

static void backing_storage_is_charged_until_the_last_owner_releases() {
  Budget budget;
  std::shared_ptr<ParserStorage> storage;
  CHECK_EQ(ParserStorage::create(budget, storage, 8192), KIRINO_OK);
  const auto owner = budget.usage();
  CHECK_GT(owner.bytes, sizeof(ParserStorage));
  CHECK_EQ(owner.objects, 1u);
  auto resource = std::static_pointer_cast<std::pmr::memory_resource>(storage);
  storage.reset();
  for (const size_t alignment : {1, 8, 16, 64, 256, 4096}) {
    auto *data = static_cast<uint8_t *>(resource->allocate(800, alignment));
    CHECK_EQ(reinterpret_cast<uintptr_t>(data) % alignment, 0u);
    std::fill_n(data, 800, 42);
    CHECK_EQ(data[799], 42);
    CHECK_GT(budget.usage().bytes, owner.bytes + 800);
    resource->deallocate(data, 800, alignment);
    unchanged(owner, budget.usage());
  }
  resource.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
}

static void growth_admission_preserves_live_storage_and_accounts_overlap() {
  for (const size_t capacity : {2048, 8192}) {
    Budget budget;
    std::shared_ptr<ParserStorage> storage;
    CHECK_EQ(ParserStorage::create(budget, storage, capacity), KIRINO_OK);
    const auto owner = budget.usage().bytes;
    {
      std::pmr::vector<uint8_t> data(storage.get());
      data.resize(1500, 7);
      const auto before = storage->usage();
      const auto charged = budget.usage();
      if (capacity == 2048) {
        refused([&] { data.reserve(1800); });
        unchanged(charged, budget.usage());
        CHECK_EQ(storage->usage().occupied_bytes, before.occupied_bytes);
      } else {
        data.reserve(1800);
        CHECK_GT(storage->usage().peak_occupied_bytes, before.occupied_bytes + 1800);
        CHECK_EQ(storage->usage().live_blocks, 1u);
        CHECK_EQ(budget.usage().bytes, owner + storage->usage().occupied_bytes);
      }
      CHECK_EQ(data.size(), 1500u);
      CHECK(std::all_of(data.begin(), data.end(), [](auto value) { return value == 7; }));
      CHECK_LE(storage->usage().peak_occupied_bytes, storage->capacity());
    }
    CHECK_EQ(storage->usage().live_blocks, 0u);
    auto *whole = storage->allocate(storage->capacity() - 512, 16);
    storage->deallocate(whole, storage->capacity() - 512, 16);
    CHECK_EQ(storage->usage().occupied_bytes, 0u);
    CHECK_EQ(budget.usage().bytes, owner);
  }
}

static void allocation_blocks_and_logical_owners_have_separate_limits() {
  Limits limits;
  limits.parser.objects = 1;
  Budget budget(limits);
  std::shared_ptr<ParserStorage> storage, second;
  CHECK_EQ(ParserStorage::create(budget, storage), KIRINO_OK);
  std::array<void *, 4096> blocks{};
  for (auto &block : blocks)
    block = storage->allocate(1);
  CHECK_EQ(storage->usage().live_blocks, limits.max_parser_allocations);
  CHECK_EQ(budget.usage().objects, 1u);
  const auto before = budget.usage();
  refused([&] { (void)storage->allocate(1); });
  unchanged(before, budget.usage());
  CHECK_EQ(ParserStorage::create(budget, second), KIRINO_LIMIT);
  CHECK(!second);
  for (auto block : blocks)
    storage->deallocate(block, 1);
  auto *retry = storage->allocate(900);
  storage->deallocate(retry, 900);
  storage.reset();
  CHECK_EQ(ParserStorage::create(budget, second), KIRINO_OK);
  second.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void invalid_requests_preserve_owner_and_data() {
  Budget budget;
  std::shared_ptr<ParserStorage> storage;
  CHECK_EQ(ParserStorage::create(budget, storage, 255), KIRINO_LIMIT);
  CHECK_EQ(ParserStorage::create(budget, storage, SIZE_MAX), KIRINO_LIMIT);
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(ParserStorage::create(budget, storage, 1024), KIRINO_OK);
  auto *data = static_cast<uint8_t *>(storage->allocate(32));
  std::fill_n(data, 32, 71);
  const auto before = budget.usage();
  for (const auto alignment : {size_t{0}, size_t{3}, size_t{1} << (sizeof(size_t) * 8 - 1)})
    refused([&] { (void)storage->allocate(1, alignment); });
  refused([&] { (void)storage->allocate(SIZE_MAX, 16); });
  refused([&] { (void)storage->allocate(1024, 16); });
  unchanged(before, budget.usage());
  CHECK_EQ(storage->usage().live_blocks, 1u);
  CHECK(std::all_of(data, data + 32, [](auto value) { return value == 71; }));
  storage->deallocate(data, 32);
  auto *empty = storage->allocate(0);
  storage->deallocate(empty, 0);
  Limits tiny;
  tiny.parser.bytes = sizeof(ParserStorage) + 512 + 255;
  Budget tiny_budget(tiny);
  std::shared_ptr<ParserStorage> tiny_storage;
  CHECK_EQ(ParserStorage::create(tiny_budget, tiny_storage), KIRINO_LIMIT);
  CHECK_EQ(tiny_budget.usage().bytes, 0u);
}

static void aggregate_category_and_parent_admission_recover() {
  for (const int pressure : {0, 1, 2}) {
    Limits limits;
    limits.parser.bytes = 16384;
    limits.caller_retention.bytes = 24576;
    auto parent = std::make_shared<kirino::storage::RetainedBudget>(24576);
    Budget budget(limits, parent);
    std::shared_ptr<ParserStorage> primary, peer;
    CHECK_EQ(ParserStorage::create(budget, primary, 8192), KIRINO_OK);
    CHECK_EQ(ParserStorage::create(budget, peer, 8192), KIRINO_OK);
    auto *data = static_cast<uint8_t *>(primary->allocate(512));
    std::fill_n(data, 512, 19);
    std::shared_ptr<const Reservation> competing;
    kirino::storage::RetainedLease external;
    if (pressure == 0)
      competing =
          budget.reserve(StorageKind::parser, budget.available_bytes(StorageKind::parser) - 128);
    else if (pressure == 1)
      competing = budget.reserve(StorageKind::sample,
                                 limits.caller_retention.bytes - budget.usage().bytes - 128);
    else
      external = kirino::storage::RetainedLease(parent, parent->available() - 128);
    const auto before = budget.usage(), category = budget.usage(StorageKind::parser);
    const auto parent_before = parent->usage().bytes;
    refused([&] { (void)peer->allocate(512); });
    unchanged(before, budget.usage());
    unchanged(category, budget.usage(StorageKind::parser));
    CHECK_EQ(parent->usage().bytes, parent_before);
    CHECK_EQ(peer->usage().live_blocks, 0u);
    CHECK(std::all_of(data, data + 512, [](auto value) { return value == 19; }));
    competing.reset();
    external.reset();
    auto *retry = peer->allocate(512);
    peer->deallocate(retry, 512);
    primary->deallocate(data, 512);
    peer.reset();
    primary.reset();
    CHECK_EQ(budget.usage().bytes, 0u);
    CHECK_EQ(parent->usage().bytes, 0u);
  }
}

struct PhysicalAllocation {
  void *pointer;
  size_t bytes;
};

static std::array<PhysicalAllocation, 16> allocations;
static size_t allocation_count;

static void record_allocation(void *pointer, size_t bytes) {
  if (allocation_count < allocations.size())
    allocations[allocation_count++] = {pointer, bytes};
}

static Budget *observed_budget;
static kirino::storage::RetainedBudget *observed_parent;
static size_t expected_parent_bytes;
static void *observed_pointer;
static size_t expected_bytes, expected_objects;
static bool physical_free_observed, charge_survived_free;

static void observe_free(void *pointer) {
  if (pointer != observed_pointer)
    return;
  physical_free_observed = true;
  const auto usage = observed_budget->usage();
  charge_survived_free = usage.bytes == expected_bytes && usage.objects == expected_objects &&
                         observed_parent->usage().bytes == expected_parent_bytes;
}

static void watch_free(Budget &budget, kirino::storage::RetainedBudget &parent, void *pointer) {
  observed_parent = &parent;
  expected_parent_bytes = parent.usage().bytes;
  observed_budget = &budget;
  observed_pointer = pointer;
  const auto usage = budget.usage();
  expected_bytes = usage.bytes;
  expected_objects = usage.objects;
  physical_free_observed = charge_survived_free = false;
  allocation_failure::on_deallocate = observe_free;
}

static void checked_free() {
  allocation_failure::on_deallocate = nullptr;
  CHECK(physical_free_observed);
  CHECK(charge_survived_free);
}

static void owner_and_weak_control_stay_charged_through_physical_free() {
  auto parent = std::make_shared<kirino::storage::RetainedBudget>(128 * 1024 * 1024);
  Budget budget({}, parent);
  std::shared_ptr<ParserStorage> storage;
  allocation_count = 0;
  allocation_failure::on_allocate = record_allocation;
  const auto status = ParserStorage::create(budget, storage);
  allocation_failure::on_allocate = nullptr;
  CHECK_EQ(status, KIRINO_OK);
  CHECK_GT(allocation_count, 1u);
  const auto control = allocations[allocation_count - 1];
  CHECK_LE(control.bytes, 256u);
  const auto object = storage.get();
  std::weak_ptr<ParserStorage> weak(storage);
  allocation_count = 0;
  allocation_failure::on_allocate = record_allocation;
  auto *data = storage->allocate(800, 64);
  allocation_failure::on_allocate = nullptr;
  CHECK_EQ(allocation_count, 1u);
  watch_free(budget, *parent, allocations[0].pointer);
  storage->deallocate(data, 800, 64);
  checked_free();
  const auto owner = budget.usage();
  watch_free(budget, *parent, object);
  storage.reset();
  checked_free();
  CHECK(weak.expired());
  unchanged(owner, budget.usage());
  watch_free(budget, *parent, control.pointer);
  weak.reset();
  checked_free();
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
  CHECK_EQ(parent->usage().bytes, 0u);
  std::cout << "physical object/control free retained owner=" << owner.bytes
            << " control=" << control.bytes << " bytes through weak release\n";
}

static void matched_allocation_failures_roll_back_and_retry() {
  auto parent = std::make_shared<kirino::storage::RetainedBudget>(128 * 1024 * 1024);
  Budget budget({}, parent);
  std::shared_ptr<ParserStorage> storage;
  allocation_count = 0;
  allocation_failure::on_allocate = record_allocation;
  const auto status = ParserStorage::create(budget, storage);
  allocation_failure::on_allocate = nullptr;
  CHECK_EQ(status, KIRINO_OK);
  const auto creation = allocations;
  const auto count = allocation_count;
  CHECK_GT(count, 1u);
  storage.reset();
  for (size_t target = 0; target < count; ++target) {
    size_t skip = 0;
    for (size_t i = 0; i < target; ++i)
      if (creation[i].bytes == creation[target].bytes)
        ++skip;
    allocation_failure::arm(creation[target].bytes, skip);
    const auto failed = ParserStorage::create(budget, storage);
    allocation_failure::next_size = 0;
    CHECK_EQ(failed, KIRINO_NO_MEMORY);
    CHECK_EQ(allocation_failure::match_count.load(), skip + 1);
    CHECK(!storage);
    CHECK_EQ(parent->usage().bytes, 0u);
    std::cout << "matched create allocation=" << creation[target].bytes << " skip=" << skip
              << " status=" << failed << '\n';
    CHECK_EQ(budget.usage().bytes, 0u);
    CHECK_EQ(budget.usage().objects, 0u);
    CHECK_EQ(ParserStorage::create(budget, storage), KIRINO_OK);
    storage.reset();
  }
  CHECK_EQ(ParserStorage::create(budget, storage, 16384), KIRINO_OK);
  auto *existing = static_cast<uint8_t *>(storage->allocate(100));
  std::fill_n(existing, 100, 37);
  const auto before = budget.usage();
  const auto live = storage->usage();
  const auto parent_before = parent->usage().bytes;
  allocation_failure::arm(4096);
  const auto failed = kirino::api::boundary([&] {
    (void)storage->allocate(4096 - 4 * sizeof(size_t), 16);
    return KIRINO_OK;
  });
  allocation_failure::next_size = 0;
  CHECK_EQ(failed, KIRINO_NO_MEMORY);
  CHECK_EQ(allocation_failure::match_count.load(), 1u);
  unchanged(before, budget.usage());
  CHECK_EQ(parent->usage().bytes, parent_before);
  std::cout << "matched aligned allocation=4096 status=" << failed
            << " matches=" << allocation_failure::match_count.load() << '\n';
  CHECK_EQ(storage->usage().occupied_bytes, live.occupied_bytes);
  CHECK_EQ(storage->usage().live_blocks, live.live_blocks);
  CHECK(std::all_of(existing, existing + 100, [](auto value) { return value == 37; }));
  auto *retry = storage->allocate(4096 - 4 * sizeof(size_t), 16);
  storage->deallocate(retry, 4096 - 4 * sizeof(size_t), 16);
  storage->deallocate(existing, 100);
  storage.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
}

int main(int argc, char **) {
  try {
    if (argc > 1) {
      matched_allocation_failures_roll_back_and_retry();
      std::cout << "PASS matched MMT object/control/aligned allocation rollback\n";
      return 0;
    }
    backing_storage_is_charged_until_the_last_owner_releases();
    growth_admission_preserves_live_storage_and_accounts_overlap();
    allocation_blocks_and_logical_owners_have_separate_limits();
    invalid_requests_preserve_owner_and_data();
    aggregate_category_and_parent_admission_recover();
    owner_and_weak_control_stay_charged_through_physical_free();
    std::cout << "PASS MMT parser storage budget and physical lifetime\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
