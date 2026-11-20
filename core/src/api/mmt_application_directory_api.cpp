// SPDX-License-Identifier: MPL-2.0
#include "mmt/application_directory.hpp"
#include "mmt/application_presentation.hpp"
#include "si/si_internal.hpp"

namespace {
using namespace kirino::mmt;

std::string_view path(const uint8_t *value, size_t size) {
  return size ? std::string_view(reinterpret_cast<const char *>(value), size) : std::string_view{};
}

template <class Result, class Read>
KirinoStatus query(const KirinoMMTApplicationResourceScope *scope, const uint8_t *prefix,
                   size_t size, Result *out, Read read) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!scope || (!prefix && size))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] { return read(*scope, path(prefix, size), *out); });
}

std::shared_ptr<const ApplicationResourceVersion>
version(const KirinoMMTApplicationSnapshot &snapshot,
        const KirinoMMTApplicationResourceScope &scope) {
  if (resource_scope_matches(snapshot.baseline.resources, scope))
    return snapshot.baseline.resources;
  for (const auto &entry : snapshot.history)
    if (resource_scope_matches(entry.resources, scope))
      return entry.resources;
  return {};
}
} // namespace

KirinoStatus kirino_mmt_application_data_directory(KirinoMMTApplicationData *data,
                                                   const KirinoMMTApplicationResourceScope *scope,
                                                   const uint8_t *prefix, size_t size,
                                                   KirinoMMTApplicationDirectoryResult *out) {
  return query(scope, prefix, size, out, [&](const auto &s, auto p, auto &result) {
    return data ? data->directory(s, p, result) : KIRINO_INVALID_DATA;
  });
}

KirinoStatus kirino_mmt_application_data_cache_directory(
    KirinoMMTApplicationData *data, const KirinoMMTApplicationResourceScope *scope,
    const uint8_t *prefix, size_t size, KirinoMMTApplicationDirectoryCacheResult *out) {
  return query(scope, prefix, size, out, [&](const auto &s, auto p, auto &result) {
    return data ? data->cache_directory(s, p, result) : KIRINO_INVALID_DATA;
  });
}

KirinoStatus kirino_mmt_application_snapshot_directory(
    const KirinoMMTApplicationSnapshot *snapshot, const KirinoMMTApplicationResourceScope *scope,
    const uint8_t *prefix, size_t size, KirinoMMTApplicationDirectoryResult *out) {
  return query(scope, prefix, size, out, [&](const auto &s, auto p, auto &result) {
    return snapshot ? read_directory_version(version(*snapshot, s), s, p, result)
                    : KIRINO_INVALID_DATA;
  });
}

KirinoStatus kirino_mmt_application_snapshot_cache_directory(
    const KirinoMMTApplicationSnapshot *snapshot, const KirinoMMTApplicationResourceScope *scope,
    const uint8_t *prefix, size_t size, KirinoMMTApplicationDirectoryCacheResult *out) {
  return query(scope, prefix, size, out, [&](const auto &s, auto p, auto &result) {
    return snapshot ? cache_directory_version(version(*snapshot, s), s, p, result)
                    : KIRINO_INVALID_DATA;
  });
}

KirinoStatus
kirino_mmt_application_projection_directory(const KirinoMMTApplicationProjection *projection,
                                            const KirinoMMTApplicationResourceScope *scope,
                                            const uint8_t *prefix, size_t size,
                                            KirinoMMTApplicationDirectoryResult *out) {
  return query(scope, prefix, size, out, [&](const auto &s, auto p, auto &result) {
    return projection ? read_directory_version(projection->resources, s, p, result)
                      : KIRINO_INVALID_DATA;
  });
}

KirinoStatus
kirino_mmt_application_projection_cache_directory(const KirinoMMTApplicationProjection *projection,
                                                  const KirinoMMTApplicationResourceScope *scope,
                                                  const uint8_t *prefix, size_t size,
                                                  KirinoMMTApplicationDirectoryCacheResult *out) {
  return query(scope, prefix, size, out, [&](const auto &s, auto p, auto &result) {
    return projection ? cache_directory_version(projection->resources, s, p, result)
                      : KIRINO_INVALID_DATA;
  });
}

bool kirino_mmt_application_data_is_directory_current(
    const KirinoMMTApplicationData *data, const KirinoMMTApplicationDirectorySnapshot *proof) {
  return data && proof && data->is_current(*proof);
}

bool kirino_mmt_application_projection_is_directory_current(
    const KirinoMMTApplicationProjection *projection,
    const KirinoMMTApplicationDirectorySnapshot *proof) {
  return projection && proof && directory_version_current(projection->resources, *proof);
}

const KirinoMMTApplicationDirectorySnapshotView *kirino_mmt_application_directory_snapshot_view(
    const KirinoMMTApplicationDirectorySnapshot *snapshot) {
  return snapshot ? &snapshot->view : nullptr;
}

void kirino_mmt_application_directory_snapshot_retain(
    const KirinoMMTApplicationDirectorySnapshot *snapshot) {
  if (snapshot)
    snapshot->references.fetch_add(1, std::memory_order_relaxed);
}

void kirino_mmt_application_directory_snapshot_release(
    const KirinoMMTApplicationDirectorySnapshot *snapshot) {
  if (snapshot && snapshot->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete snapshot;
}

KirinoStatus kirino_mmt_application_directory_snapshot_reserve_copied_bytes(
    const KirinoMMTApplicationDirectorySnapshot *snapshot, size_t bytes,
    KirinoInformationBytes **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!snapshot)
    return KIRINO_INVALID_DATA;
  constexpr size_t overhead = sizeof(KirinoInformationBytes) + 64;
  if (bytes > SIZE_MAX - overhead)
    return KIRINO_LIMIT;
  return kirino::api::boundary([&] {
    kirino::storage::RetainedLease lease(snapshot->budget, bytes + overhead);
    auto result = std::make_unique<KirinoInformationBytes>();
    result->retained_lease = std::move(lease);
    *out = result.release();
    return KIRINO_OK;
  });
}

const KirinoMMTApplicationDirectorySnapshot *
kirino_mmt_application_directory_cache_snapshot(const KirinoMMTApplicationDirectoryCache *cache) {
  return cache ? cache->directory : nullptr;
}

KirinoStatus
kirino_mmt_application_directory_cache_resource(const KirinoMMTApplicationDirectoryCache *cache,
                                                const uint8_t *name, size_t size,
                                                KirinoMMTApplicationResourceResult *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!cache || !name || !size)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary(
      [&] { return read_cached_directory(*cache, path(name, size), *out); });
}

void kirino_mmt_application_directory_cache_retain(KirinoMMTApplicationDirectoryCache *cache) {
  if (cache)
    cache->references.fetch_add(1, std::memory_order_relaxed);
}

void kirino_mmt_application_directory_cache_release(KirinoMMTApplicationDirectoryCache *cache) {
  if (cache && cache->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete cache;
}

uint64_t kirino_mmt_application_projection_resource_revision(
    const KirinoMMTApplicationProjection *projection) {
  if (!projection || !projection->resources)
    return 0;
  std::lock_guard lock(projection->resources->mutex);
  return projection->resources->revision;
}
