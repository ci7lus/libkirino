// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "failing_new.hpp"
#include "mmt/index.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include <iostream>
static bool refuse_large = false;

int main() {
  try {
    using namespace kirino::mmt;
    Budget budget;
    {
      auto identities = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{731});
      Parser parser({{731}, 1}, identities, 1, budget);
      auto wire = mmt_evidence_fixture::compressed(
          1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_fixture::video_discovery_message(1)));
      mmt_fixture::append_video_access_unit(wire, 1);
      CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
      std::shared_ptr<const Sample> sample;
      CHECK_EQ(parser.next(sample), KIRINO_OK);
      Index index(budget);
      const auto before = budget.usage(StorageKind::index).bytes;
      refuse_large = true;
      allocation_failure::on_allocate = [](void *p, size_t size) {
        if (refuse_large && size >= 128 * 1024) {
          refuse_large = false;
          std::free(p);
          throw std::bad_alloc{};
        }
      };
      index.observe(*sample, parser);
      allocation_failure::on_allocate = nullptr;
      CHECK(!refuse_large);
      CHECK_EQ(index.size(), 0u);
      CHECK_EQ(budget.usage(StorageKind::index).bytes, before);
      index.observe(*sample, parser);
      CHECK_EQ(index.size(), 1u);
      CHECK_GT(budget.usage(StorageKind::index).bytes, before);
    }
    CHECK_EQ(budget.usage().bytes, 0u);
  } catch (const std::exception &e) {
    allocation_failure::on_allocate = nullptr;
    std::cerr << e.what() << '\n';
    return 1;
  }
}
