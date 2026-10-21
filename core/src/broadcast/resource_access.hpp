// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "collector.hpp"

namespace kirino::broadcast {
KirinoModuleKey public_key(const ModuleKey &);
ModuleKey internal_key(const KirinoModuleKey &);
KirinoStatus reserve_copy(const std::shared_ptr<BroadcastBudget> &, size_t,
                          KirinoInformationBytes **);

struct ResourceProjection {
  KirinoModuleBundleView view{};
  std::shared_ptr<const ModuleMetadata> metadata;
  std::shared_ptr<BroadcastBudget> budget;
  std::unique_ptr<BroadcastLease> lease;
  std::vector<KirinoResourceView> views;
  std::vector<KirinoResourceParameterView> parameters;
};

struct WaitControl {
  ModuleKey key;
  std::atomic<KirinoBroadcastAccessState> invalidated{KIRINO_BROADCAST_ACCESS_PENDING};
  std::shared_ptr<BroadcastLease> quota;

  void invalidate(KirinoBroadcastAccessState state) {
    invalidated.store(state);
    std::atomic_store(&quota, std::shared_ptr<BroadcastLease>{});
  }
};
} // namespace kirino::broadcast

struct KirinoResource {
  KirinoModuleBundle *bundle = nullptr;
  size_t ordinal = 0;
};

struct KirinoModuleBundle {
  std::atomic<size_t> references{1};
  std::shared_ptr<const kirino::broadcast::ResourceProjection> projection;
  std::shared_ptr<const kirino::broadcast::ModuleContent> content;
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
  std::unique_ptr<KirinoResource[]> resources;
};

struct KirinoModuleMetadata {
  std::atomic<size_t> references{1};
  std::shared_ptr<const kirino::broadcast::ResourceProjection> projection;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};

struct KirinoBroadcastWait {
  std::mutex mutex;
  std::atomic<bool> cancelled{false};
  KirinoBroadcast *collector = nullptr;
  KirinoModuleKey key{};
  uint64_t deadline = 0;
  bool terminal = false;
  KirinoModuleResult result{KIRINO_BROADCAST_ACCESS_PENDING, 0, nullptr};
  std::unique_ptr<kirino::broadcast::BroadcastLease> storage;
  std::shared_ptr<kirino::broadcast::WaitControl> control;
  ~KirinoBroadcastWait();
};
