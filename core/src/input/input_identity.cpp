// SPDX-License-Identifier: MPL-2.0
#include "api/monotonic_id.hpp"
#include "catalog/catalog_internal.hpp"
#include "input_internal.hpp"
#include <memory>

namespace {
std::atomic<uint64_t> next_source{1};
}

namespace kirino {
KirinoStatus next_acquisition(KirinoSourceIdentity &identity, KirinoObservationID &out) noexcept {
  uint64_t epoch;
  if (!kirino::api::allocate_monotonic(identity.next_epoch, epoch))
    return KIRINO_LIMIT;
  out = {identity.id, epoch};
  return KIRINO_OK;
}
} // namespace kirino

KirinoStatus kirino::create_source_identity(std::shared_ptr<storage::RetainedBudget> parent,
                                            KirinoSourceIdentity **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    if (!parent)
      parent = std::make_shared<storage::RetainedBudget>(8 * 1024 * 1024);
    storage::RetainedLease reservation(parent, sizeof(KirinoSourceIdentity) + 64);
    auto identity = std::make_unique<KirinoSourceIdentity>();
    identity->reservation = std::move(reservation);
    if (!kirino::api::allocate_monotonic(next_source, identity->id.value))
      return KIRINO_LIMIT;
    identity->catalog = kirino::catalog::Identities::create(identity->id, parent);
    *out = identity.release();
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_source_identity_create(KirinoSourceIdentity **out) {
  return kirino::create_source_identity({}, out);
}

extern "C" KirinoSourceID kirino_source_identity_id(const KirinoSourceIdentity *identity) {
  return identity ? identity->id : KirinoSourceID{};
}

extern "C" void kirino_source_identity_retain(KirinoSourceIdentity *identity) {
  if (identity)
    identity->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_source_identity_release(KirinoSourceIdentity *identity) {
  if (identity && identity->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete identity;
}
