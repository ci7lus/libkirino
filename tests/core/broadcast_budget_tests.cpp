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
    std::cout << "Broadcast owner budget checks passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
