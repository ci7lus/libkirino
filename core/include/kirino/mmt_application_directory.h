/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_MMT_APPLICATION_DIRECTORY_H
#define KIRINO_MMT_APPLICATION_DIRECTORY_H
#include "mmt_application_presentation.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoMMTApplicationDirectorySnapshot KirinoMMTApplicationDirectorySnapshot;
typedef struct KirinoMMTApplicationDirectoryCache KirinoMMTApplicationDirectoryCache;

typedef struct {
  KirinoBytesView path; /* Relative to the scope's base directory, including this prefix. */
  KirinoMMTApplicationResourceStatus status;
} KirinoMMTApplicationDirectoryFileView;

typedef struct {
  KirinoMMTApplicationResourceScope scope;
  KirinoBytesView prefix;
  uint64_t revision;
  bool membership_complete;
  const KirinoMMTApplicationDirectoryFileView *files;
  size_t file_count, received_count;
} KirinoMMTApplicationDirectorySnapshotView;

typedef struct {
  KirinoMMTApplicationResourceStatus status;
  KirinoMMTApplicationDirectorySnapshot
      *directory; /* Owned metadata, including for PENDING/ABSENT. */
} KirinoMMTApplicationDirectoryResult;

typedef struct {
  KirinoMMTApplicationResourceStatus status;
  KirinoMMTApplicationDirectoryCache *cache; /* Owned only when AVAILABLE. */
} KirinoMMTApplicationDirectoryCacheResult;

/* Prefix is relative to scope's base directory. Empty or "./" selects the root;
 * other prefixes must end in '/'. Unsafe or non-UTF-8 paths are INVALID_DATA.
 * AVAILABLE requires a closed subtree manifest and every declared file body.
 * An empty declared directory is AVAILABLE; an undeclared prefix is ABSENT. */
KirinoStatus kirino_mmt_application_data_directory(KirinoMMTApplicationData *,
                                                   const KirinoMMTApplicationResourceScope *,
                                                   const uint8_t *, size_t,
                                                   KirinoMMTApplicationDirectoryResult *);
KirinoStatus kirino_mmt_application_snapshot_directory(const KirinoMMTApplicationSnapshot *,
                                                       const KirinoMMTApplicationResourceScope *,
                                                       const uint8_t *, size_t,
                                                       KirinoMMTApplicationDirectoryResult *);
KirinoStatus kirino_mmt_application_projection_directory(const KirinoMMTApplicationProjection *,
                                                         const KirinoMMTApplicationResourceScope *,
                                                         const uint8_t *, size_t,
                                                         KirinoMMTApplicationDirectoryResult *);
const KirinoMMTApplicationDirectorySnapshotView *
kirino_mmt_application_directory_snapshot_view(const KirinoMMTApplicationDirectorySnapshot *);
void kirino_mmt_application_directory_snapshot_retain(
    const KirinoMMTApplicationDirectorySnapshot *);
void kirino_mmt_application_directory_snapshot_release(
    const KirinoMMTApplicationDirectorySnapshot *);
/* Charge retained language-binding copies to the same metadata quota. The lease
 * does not retain file bodies; release with kirino_information_bytes_release. */
KirinoStatus kirino_mmt_application_directory_snapshot_reserve_copied_bytes(
    const KirinoMMTApplicationDirectorySnapshot *, size_t, KirinoInformationBytes **);

/* Complete bundles atomically retain matching immutable bodies. Snapshots and
 * currentness proofs own metadata only. Unrelated prefix updates do not expire
 * a complete proof. A retired scope is never combined with its replacement. */
KirinoStatus kirino_mmt_application_data_cache_directory(
    KirinoMMTApplicationData *, const KirinoMMTApplicationResourceScope *, const uint8_t *, size_t,
    KirinoMMTApplicationDirectoryCacheResult *);
KirinoStatus kirino_mmt_application_snapshot_cache_directory(
    const KirinoMMTApplicationSnapshot *, const KirinoMMTApplicationResourceScope *,
    const uint8_t *, size_t, KirinoMMTApplicationDirectoryCacheResult *);
KirinoStatus kirino_mmt_application_projection_cache_directory(
    const KirinoMMTApplicationProjection *, const KirinoMMTApplicationResourceScope *,
    const uint8_t *, size_t, KirinoMMTApplicationDirectoryCacheResult *);
bool kirino_mmt_application_data_is_directory_current(
    const KirinoMMTApplicationData *, const KirinoMMTApplicationDirectorySnapshot *);
bool kirino_mmt_application_projection_is_directory_current(
    const KirinoMMTApplicationProjection *, const KirinoMMTApplicationDirectorySnapshot *);
/* Borrowed metadata; retain it independently to keep a receipt after release. */
const KirinoMMTApplicationDirectorySnapshot *
kirino_mmt_application_directory_cache_snapshot(const KirinoMMTApplicationDirectoryCache *);
KirinoStatus
kirino_mmt_application_directory_cache_resource(const KirinoMMTApplicationDirectoryCache *,
                                                const uint8_t *, size_t,
                                                KirinoMMTApplicationResourceResult *);
void kirino_mmt_application_directory_cache_retain(KirinoMMTApplicationDirectoryCache *);
void kirino_mmt_application_directory_cache_release(KirinoMMTApplicationDirectoryCache *);
/* Allocation-free, coalesced index/body/limit revision for the projected version.
 * Zero means no qualified resource version. Receipt checks do not compare this
 * global revision: another subtree's progress cannot invalidate a stored prefix. */
uint64_t
kirino_mmt_application_projection_resource_revision(const KirinoMMTApplicationProjection *);

#ifdef __cplusplus
}
#endif
#endif
