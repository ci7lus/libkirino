// SPDX-License-Identifier: MPL-2.0
#include "application_presentation.hpp"

KirinoStatus KirinoMMTApplicationData::snapshot(KirinoMMTApplicationSnapshot **out) {
  std::lock_guard lock(mutex_);
  const auto bytes = sizeof(KirinoMMTApplicationSnapshot) + 64 + count_ * sizeof(Change);
  kirino::storage::RetainedLease lease(budget_, bytes);
  auto result = std::make_unique<KirinoMMTApplicationSnapshot>();
  result->lease = std::move(lease);
  result->cursor = {id_, request_, observation_, sequence_};
  result->evicted_through = std::max(evicted_through_, lost_at_);
  result->status = status_;
  const auto resources = resources_->snapshot();
  const auto directories = resources_->directories();
  presentation_history_ = true;
  result->baseline = {{KIRINO_MMT_APPLICATION_ROUTE, sequence_, state(), nullptr, nullptr, nullptr},
                      table_,
                      directories,
                      layout_,
                      nullptr,
                      resources};
  result->history.reserve(count_);
  for (size_t i = 0; i < count_; ++i) {
    auto &entry = history_[(first_ + i) % history_limit_];
    if (!entry.resources && directories && entry.directories == directories)
      entry.resources = resources;
    result->history.push_back(entry);
  }
  *out = result.release();
  return KIRINO_OK;
}

KirinoStatus KirinoMMTApplicationSnapshot::resource(const KirinoMMTApplicationResourceScope &scope,
                                                    std::string_view path,
                                                    KirinoMMTApplicationResourceResult &out) const {
  auto status = kirino::mmt::read_resource_version(baseline.resources, scope, path, out);
  if (status != KIRINO_OK || out.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE)
    return status;
  for (const auto &entry : history) {
    status = kirino::mmt::read_resource_version(entry.resources, scope, path, out);
    if (status != KIRINO_OK || out.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE)
      return status;
  }
  return KIRINO_OK;
}
