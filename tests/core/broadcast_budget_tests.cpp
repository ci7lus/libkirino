// SPDX-License-Identifier: MPL-2.0
#include "broadcast/budget.hpp"
#include "check.hpp"
#include <iostream>
using namespace kirino::broadcast;

int main() {
  try {
    auto budget = std::make_shared<BroadcastBudget>(1024, 3);
    int owner = 0;
    auto first = budget->reserve(768, &owner, true);
    auto second = budget->reserve(768, &owner, true);
    CHECK_EQ(budget->retained_bytes(), 768);
    CHECK_EQ(budget->handle_count(), 2);
    bool limited = false;
    try {
      auto rejected = budget->reserve(257);
    } catch (const kirino::api::Error &e) {
      limited = e.status == KIRINO_LIMIT;
    }
    CHECK(limited);
    auto third = budget->reserve(256, nullptr, true);
    limited = false;
    try {
      auto rejected = budget->reserve(0, nullptr, true);
    } catch (const kirino::api::Error &e) {
      limited = e.status == KIRINO_LIMIT;
    }
    CHECK(limited);
    CHECK_EQ(budget->retained_bytes(), 1024);
    first.reset();
    CHECK_EQ(budget->retained_bytes(), 1024);
    second.reset();
    CHECK_EQ(budget->retained_bytes(), 256);
    third.reset();
    CHECK_EQ(budget->handle_count(), 0);
    auto workspace = budget->reserve(1024);
    workspace->resize(768);
    CHECK_EQ(budget->retained_bytes(), 768);
    auto remaining = budget->reserve(256);
    CHECK_EQ(budget->retained_bytes(), 1024);
    workspace.reset();
    remaining.reset();
    auto retained = budget->reserve(1024);
    budget.reset();
    retained.reset();
    auto categorized = std::make_shared<BroadcastBudget>(1024, 8, 128);
    auto work = categorized->reserve(256);
    limited = false;
    try {
      work->commit_metadata(129);
    } catch (const kirino::api::Error &e) {
      limited = e.status == KIRINO_LIMIT;
    }
    CHECK(limited);
    CHECK_EQ(categorized->retained_bytes(), 256);
    work->commit_metadata(128);
    auto wire = categorized->reserve(896);
    CHECK_EQ(categorized->retained_bytes(), 1024);
    {
      auto measured = std::make_shared<BroadcastBudget>(4096, 8, 4096, 8, 8, 1024);
      auto wire_charge =
          measured->reserve(128, nullptr, false, LeaseKind::storage, LeaseCategory::wire);
      wire_charge->resize(256);
      wire_charge->commit_metadata(256);
      auto metadata_charge = measured->reserve(64);
      metadata_charge->commit_metadata(64);
      auto copied_charge = measured->reserve(32, nullptr, false, LeaseKind::copied_bytes);
      auto usage = measured->usage();
      CHECK_EQ(usage.wire_bytes, 256);
      CHECK_EQ(usage.metadata_storage_bytes, 64);
      CHECK_EQ(usage.metadata_bytes, 320);
      CHECK_EQ(usage.copied_bytes, 32);
      CHECK_EQ(usage.retained_bytes, 352);
      CHECK_EQ(usage.control_bytes + usage.metadata_storage_bytes + usage.wire_bytes +
                   usage.expanded_bytes + usage.ingress_bytes + usage.raw_bytes +
                   usage.event_bytes + usage.copied_bytes,
               usage.retained_bytes);
      copied_charge.reset();
      metadata_charge.reset();
      wire_charge.reset();
      CHECK_EQ(measured->usage().retained_bytes, 0);
      CHECK_EQ(measured->usage().wire_bytes, 0);
    }
    std::cout << "Broadcast owner budget checks passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
