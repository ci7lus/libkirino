// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_directory.h"
#include "mmt/application_resources_internal.hpp"

struct KirinoMMTApplicationDirectorySnapshot {
  mutable std::atomic<size_t> references{1};
  kirino::storage::RetainedLease lease;
  std::shared_ptr<kirino::storage::RetainedBudget> budget;
  KirinoMMTApplicationDirectorySnapshotView view{};
  KirinoMMTApplicationResourceStatus status = KIRINO_MMT_APPLICATION_RESOURCE_PENDING;
  std::string prefix;
  std::vector<std::string> paths;
  std::vector<uint64_t> file_incarnations;
  std::vector<KirinoMMTApplicationDirectoryFileView> files;
};

struct KirinoMMTApplicationDirectoryCache {
  std::atomic<size_t> references{1};
  kirino::storage::RetainedLease lease;
  KirinoMMTApplicationDirectorySnapshot *directory = nullptr;
  std::vector<kirino::mmt::resource_detail::Resource> resources;

  ~KirinoMMTApplicationDirectoryCache() {
    kirino_mmt_application_directory_snapshot_release(directory);
  }
};

namespace kirino::mmt {
bool resource_scope_matches(const std::shared_ptr<const ApplicationResourceVersion> &,
                            const KirinoMMTApplicationResourceScope &) noexcept;
KirinoStatus read_directory_version(const std::shared_ptr<const ApplicationResourceVersion> &,
                                    const KirinoMMTApplicationResourceScope &, std::string_view,
                                    KirinoMMTApplicationDirectoryResult &);
KirinoStatus cache_directory_version(const std::shared_ptr<const ApplicationResourceVersion> &,
                                     const KirinoMMTApplicationResourceScope &, std::string_view,
                                     KirinoMMTApplicationDirectoryCacheResult &);
bool directory_version_current(const std::shared_ptr<const ApplicationResourceVersion> &,
                               const KirinoMMTApplicationDirectorySnapshot &) noexcept;
KirinoStatus read_cached_directory(const KirinoMMTApplicationDirectoryCache &, std::string_view,
                                   KirinoMMTApplicationResourceResult &);
} // namespace kirino::mmt
