// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "check.hpp"
#include "failing_new.hpp"
#include "mmt/storage.hpp"
#include <algorithm>
#include <iostream>
#include <memory_resource>

using namespace kirino::mmt;

static void backing_storage_is_charged_until_the_last_owner_releases() {
  Budget budget;
  std::shared_ptr<ParserStorage> storage;
  CHECK_EQ(ParserStorage::create(budget, storage, 4096), KIRINO_OK);
  const auto reserved = budget.usage();
  CHECK_GT(reserved.bytes, 4096u);
  CHECK_EQ(reserved.objects, 1u);
  auto resource = std::static_pointer_cast<std::pmr::memory_resource>(storage);
  storage.reset();
  auto *data = static_cast<uint8_t *>(resource->allocate(800, 64));
  CHECK_EQ(reinterpret_cast<uintptr_t>(data) % 64, 0u);
  std::fill_n(data, 800, 42);
  CHECK_EQ(data[799], 42);
  resource->deallocate(data, 800, 64);
  CHECK_EQ(budget.usage().bytes, reserved.bytes);
  resource.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
}

static void growth_admission_preserves_live_storage_and_accounts_overlap() {
  Budget budget;
  std::shared_ptr<ParserStorage> storage;
  CHECK_EQ(ParserStorage::create(budget, storage, 2048), KIRINO_OK);
  {
    std::pmr::vector<uint8_t> data(storage.get());
    data.resize(1500, 7);
    const auto before = storage->usage();
    bool refused = false;
    try {
      data.reserve(1800);
    } catch (const kirino::api::Error &error) {
      CHECK_EQ(error.status, KIRINO_LIMIT);
      refused = true;
    }
    CHECK(refused);
    CHECK_EQ(data.size(), 1500u);
    CHECK_EQ(data[1499], 7);
    CHECK_EQ(storage->usage().occupied_bytes, before.occupied_bytes);
    CHECK_LE(storage->usage().peak_occupied_bytes, storage->capacity());
  }
  CHECK_EQ(storage->usage().live_blocks, 0u);
  auto *whole = storage->allocate(storage->capacity() - 80, 16);
  storage->deallocate(whole, storage->capacity() - 80, 16);
  CHECK_EQ(storage->usage().occupied_bytes, 0u);
}

static void allocation_blocks_and_logical_owners_have_separate_limits() {
  Limits limits;
  limits.max_parser_allocations = 2;
  limits.parser.objects = 1;
  Budget budget(limits);
  std::shared_ptr<ParserStorage> storage, second;
  CHECK_EQ(ParserStorage::create(budget, storage, 4096), KIRINO_OK);
  auto *first = storage->allocate(10);
  auto *next = storage->allocate(20);
  CHECK_EQ(storage->usage().live_blocks, 2u);
  CHECK_EQ(budget.usage().objects, 1u);
  bool refused = false;
  try {
    (void)storage->allocate(30);
  } catch (const kirino::api::Error &error) {
    CHECK_EQ(error.status, KIRINO_LIMIT);
    refused = true;
  }
  CHECK(refused);
  CHECK_EQ(ParserStorage::create(budget, second, 4096), KIRINO_LIMIT);
  CHECK(!second);
  storage->deallocate(first, 10);
  storage->deallocate(next, 20);
  CHECK_EQ(storage->usage().live_blocks, 0u);
  storage.reset();
  CHECK_EQ(ParserStorage::create(budget, second, 4096), KIRINO_OK);
  second.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void failed_backing_allocation_releases_the_reservation() {
  Budget budget;
  std::shared_ptr<ParserStorage> storage;
  allocation_failure::arm(4096);
  const auto status = ParserStorage::create(budget, storage, 4096);
  allocation_failure::next_size = 0;
  CHECK_EQ(status, KIRINO_NO_MEMORY);
  CHECK_GT(allocation_failure::match_count.load(), 0u);
  CHECK(!storage);
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
  CHECK_EQ(ParserStorage::create(budget, storage, 4096), KIRINO_OK);
  storage.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
}

int main(int argc, char **) {
  try {
    if (argc > 1) {
      failed_backing_allocation_releases_the_reservation();
      std::cout << "PASS MMT backing allocation rollback\n";
      return 0;
    }
    backing_storage_is_charged_until_the_last_owner_releases();
    growth_admission_preserves_live_storage_and_accounts_overlap();
    allocation_blocks_and_logical_owners_have_separate_limits();
    std::cout << "PASS MMT parser storage budget\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
