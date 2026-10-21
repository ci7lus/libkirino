// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "carousel.hpp"
#include <map>
#include <string_view>

namespace kirino::broadcast {
enum class EntityStatus : uint8_t { parsed, opaque, malformed, capacity_exceeded };

struct BroadcastEntity {
  EntityStatus status = EntityStatus::opaque;
  std::optional<std::string> content_location, content_type;
  std::vector<std::pair<std::string, std::string>> content_type_parameters;
  std::span<const std::byte> body;
  std::vector<BroadcastEntity> parts;
};
enum class ResourceMapping : uint8_t { entity, direct, opaque };

struct ResourceMetadata {
  size_t ordinal = 0, offset = 0, length = 0;
  std::optional<std::string> content_location, content_type, locator;
  std::vector<std::pair<std::string, std::string>> content_type_parameters;
  ResourceMapping mapping = ResourceMapping::opaque;
};

struct ExpandedModuleBuffer {
  std::vector<std::byte> bytes;
  std::unique_ptr<BroadcastLease> lease;
};
struct ResourceProjection;

struct ModuleMetadata {
  mutable std::weak_ptr<const ResourceProjection> projection;
  uint64_t revision = 0;
  ModuleKey key;
  ModuleInfo info;
  ComponentContext context;
  std::vector<ResourceMetadata> resources;
  std::map<std::string, std::vector<size_t>, std::less<>> locator_index;
  std::unique_ptr<BroadcastLease> lease;
};

struct ModuleContent {
  std::shared_ptr<const ModuleMetadata> metadata;
  std::shared_ptr<const CompletedModule> module;
  std::shared_ptr<const ExpandedModuleBuffer> expanded;
  std::span<const std::byte> bytes;

  std::span<const std::byte> body(size_t ordinal) const {
    const auto &r = metadata->resources.at(ordinal);
    return bytes.subspan(r.offset, r.length);
  }
};
enum class ResourceBuildStatus : uint8_t {
  available,
  opaque,
  unsupported,
  malformed,
  capacity_exceeded
};

struct ResourceBuildResult {
  ResourceBuildStatus status = ResourceBuildStatus::malformed;
  CarouselDiagnosticReason reason = CarouselDiagnosticReason::none;
  std::optional<CarouselCapacityEvidence> capacity;
  std::shared_ptr<const ModuleContent> content;
};

struct PublishedModule {
  std::shared_ptr<const CompletedModule> module;
  ResourceBuildResult outcome;
  std::unique_ptr<BroadcastLease> lease;

  size_t resource_count() const {
    return outcome.content ? outcome.content->metadata->resources.size() : 0;
  }
};

ResourceBuildResult build_resources(std::shared_ptr<const CompletedModule>, BroadcastBudget &,
                                    const KirinoBroadcastLimits &);
} // namespace kirino::broadcast
