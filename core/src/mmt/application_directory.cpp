// SPDX-License-Identifier: MPL-2.0
#include "mmt/application_directory.hpp"
#include <algorithm>

namespace kirino::mmt {
namespace {
using namespace resource_detail;

KirinoBytesView bytes(std::string_view value) noexcept {
  return {reinterpret_cast<const uint8_t *>(value.data()), value.size()};
}

std::string_view canonical_prefix(std::string_view prefix) {
  if (prefix.empty() || prefix == "./")
    return {};
  if (prefix.size() > max_path_bytes || !prefix.ends_with('/') ||
      !valid_path(prefix.substr(0, prefix.size() - 1)))
    throw api::Error{KIRINO_INVALID_DATA};
  return prefix;
}

struct Match {
  std::string_view path;
  const File *file;
};

struct DirectoryRange {
  std::string full_prefix;
  std::vector<Match> files;
  bool closed = true;
  size_t received = 0;
  KirinoMMTApplicationResourceStatus status = KIRINO_MMT_APPLICATION_RESOURCE_ABSENT;

  DirectoryRange(const ApplicationResourceVersion &version,
                 const KirinoMMTApplicationResourceScope &scope, std::string_view prefix) {
    const auto &base = version.directories->bases[scope.directory_index];
    full_prefix.assign(base.begin(), base.end());
    if (!full_prefix.empty() && !full_prefix.ends_with('/'))
      full_prefix.push_back('/');
    const auto base_bytes = full_prefix.size();
    full_prefix += prefix;
    auto node_prefix = std::string_view(full_prefix);
    if (node_prefix.ends_with('/'))
      node_prefix.remove_suffix(1);
    const auto includes = [&](const Node &node) {
      return node.directory == scope.directory_index &&
             (std::string_view(node.path) == node_prefix ||
              std::string_view(node.path).starts_with(full_prefix));
    };
    if (!prefix.empty() && std::none_of(version.nodes.begin(), version.nodes.end(), includes))
      return;
    for (const auto &index : version.indices)
      if (includes(version.nodes[index.node]) && !index.received)
        closed = false;
    bool limited = false;
    for (auto it = version.files.lower_bound(std::string_view(full_prefix));
         it != version.files.end(); ++it) {
      if (!std::string_view(it->first).starts_with(full_prefix))
        break;
      if (it->second.directory != scope.directory_index)
        continue;
      files.push_back({std::string_view(it->first).substr(base_bytes), &it->second});
      if (it->second.resource)
        ++received;
      else if (it->second.limited)
        limited = true;
    }
    if (closed && received == files.size())
      status = KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE;
    else
      status = limited || version.limited ? KIRINO_MMT_APPLICATION_RESOURCE_LIMITED
                                          : KIRINO_MMT_APPLICATION_RESOURCE_PENDING;
  }
};

std::unique_ptr<KirinoMMTApplicationDirectorySnapshot>
snapshot(const ApplicationResourceVersion &version, const KirinoMMTApplicationResourceScope &scope,
         std::string_view prefix, const DirectoryRange &range) {
  size_t count = sizeof(KirinoMMTApplicationDirectorySnapshot) + 64 + prefix.size() +
                 range.files.size() * (sizeof(std::string) + sizeof(uint64_t) +
                                       sizeof(KirinoMMTApplicationDirectoryFileView) + 64);
  for (const auto &file : range.files)
    count += file.path.size();
  storage::RetainedLease lease(version.budget, count);
  auto result = std::make_unique<KirinoMMTApplicationDirectorySnapshot>();
  result->lease = std::move(lease);
  result->budget = version.budget;
  result->status = range.status;
  result->prefix = prefix;
  result->paths.reserve(range.files.size());
  result->files.reserve(range.files.size());
  result->file_incarnations.reserve(range.files.size());
  for (const auto &match : range.files) {
    result->paths.emplace_back(match.path);
    const auto &file = *match.file;
    result->files.push_back(
        {bytes(result->paths.back()), file.resource  ? KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE
                                      : file.limited ? KIRINO_MMT_APPLICATION_RESOURCE_LIMITED
                                                     : KIRINO_MMT_APPLICATION_RESOURCE_PENDING});
    result->file_incarnations.push_back(file.resource ? file.resource->view.receipt.file_incarnation
                                                      : 0);
  }
  result->view = {scope,         bytes(result->prefix), version.revision,
                  range.closed,  result->files.data(),  result->files.size(),
                  range.received};
  return result;
}
} // namespace

bool resource_scope_matches(const std::shared_ptr<const ApplicationResourceVersion> &version,
                            const KirinoMMTApplicationResourceScope &scope) noexcept {
  return version && scope.directory_index < version->directories->views.size() &&
         resource_detail::same_scope(version->directories->views[scope.directory_index].scope,
                                     scope);
}

KirinoStatus
read_directory_version(const std::shared_ptr<const ApplicationResourceVersion> &version,
                       const KirinoMMTApplicationResourceScope &scope, std::string_view requested,
                       KirinoMMTApplicationDirectoryResult &out) {
  const auto prefix = canonical_prefix(requested);
  if (!resource_scope_matches(version, scope)) {
    out.status = KIRINO_MMT_APPLICATION_RESOURCE_STALE;
    return KIRINO_OK;
  }
  std::lock_guard lock(version->mutex);
  const DirectoryRange range(*version, scope, prefix);
  auto result = snapshot(*version, scope, prefix, range);
  out = {range.status, result.release()};
  return KIRINO_OK;
}

KirinoStatus
cache_directory_version(const std::shared_ptr<const ApplicationResourceVersion> &version,
                        const KirinoMMTApplicationResourceScope &scope, std::string_view requested,
                        KirinoMMTApplicationDirectoryCacheResult &out) {
  const auto prefix = canonical_prefix(requested);
  if (!resource_scope_matches(version, scope)) {
    out.status = KIRINO_MMT_APPLICATION_RESOURCE_STALE;
    return KIRINO_OK;
  }
  std::lock_guard lock(version->mutex);
  const DirectoryRange range(*version, scope, prefix);
  out.status = range.status;
  if (range.status != KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE)
    return KIRINO_OK;
  auto proof = snapshot(*version, scope, prefix, range);
  storage::RetainedLease lease(version->budget,
                               sizeof(KirinoMMTApplicationDirectoryCache) + 64 +
                                   range.files.size() * sizeof(resource_detail::Resource));
  auto result = std::make_unique<KirinoMMTApplicationDirectoryCache>();
  result->lease = std::move(lease);
  result->resources.reserve(range.files.size());
  for (const auto &file : range.files)
    result->resources.push_back(file.file->resource);
  result->directory = proof.release();
  out.cache = result.release();
  return KIRINO_OK;
}

bool directory_version_current(const std::shared_ptr<const ApplicationResourceVersion> &version,
                               const KirinoMMTApplicationDirectorySnapshot &proof) noexcept {
  if (proof.status != KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE ||
      !resource_scope_matches(version, proof.view.scope))
    return false;
  try {
    std::lock_guard lock(version->mutex);
    const DirectoryRange range(*version, proof.view.scope, proof.prefix);
    if (range.status != KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE ||
        range.files.size() != proof.paths.size())
      return false;
    for (size_t i = 0; i < range.files.size(); ++i)
      if (range.files[i].path != proof.paths[i] ||
          range.files[i].file->resource->view.receipt.file_incarnation !=
              proof.file_incarnations[i])
        return false;
    return true;
  } catch (...) {
    return false;
  }
}

KirinoStatus read_cached_directory(const KirinoMMTApplicationDirectoryCache &cache,
                                   std::string_view requested,
                                   KirinoMMTApplicationResourceResult &out) {
  if (!resource_detail::valid_path(requested))
    return KIRINO_INVALID_DATA;
  const auto path = resource_detail::full_path({}, requested);
  const auto &names = cache.directory->paths;
  const auto found = std::lower_bound(names.begin(), names.end(), path);
  if (found == names.end() || *found != path) {
    out.status = KIRINO_MMT_APPLICATION_RESOURCE_ABSENT;
    return KIRINO_OK;
  }
  auto *resource = cache.resources[size_t(found - names.begin())].get();
  kirino_mmt_application_resource_retain(resource);
  out = {KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE, resource};
  return KIRINO_OK;
}
} // namespace kirino::mmt
