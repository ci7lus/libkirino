// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/application_data.hpp"

namespace kirino::mmt {
namespace resource_detail {
inline constexpr size_t max_path_bytes = 1024;
using Resource = std::shared_ptr<KirinoMMTApplicationResource>;

struct File {
  size_t directory;
  uint16_t component;
  uint32_t mpu, item;
  uint8_t version;
  Resource resource{};
  bool limited = false;
};

using Files = aribtlv::storage::Map<aribtlv::storage::String, File, std::less<>>;

struct Node {
  size_t directory;
  uint16_t tag;
  aribtlv::storage::String path;
};

struct Index {
  uint16_t component;
  uint32_t mpu;
  size_t node;
  bool received = false;
};

bool valid_path(std::string_view);
bool same_scope(const KirinoMMTApplicationResourceScope &,
                const KirinoMMTApplicationResourceScope &) noexcept;
std::string full_path(std::string_view base, std::string_view path);
} // namespace resource_detail

struct ApplicationResourceVersion {
  storage::RetainedLease lease;
  const std::shared_ptr<storage::RetainedBudget> budget;
  mutable std::mutex mutex;
  bool limited = false;
  const std::shared_ptr<const ApplicationDirectories> directories;
  resource_detail::Files files;
  aribtlv::storage::Vector<resource_detail::Node> nodes;
  aribtlv::storage::Vector<resource_detail::Index> indices;
  size_t remaining_indices = 0;
  uint64_t revision = 1;

  ApplicationResourceVersion(std::shared_ptr<storage::RetainedBudget> b,
                             std::shared_ptr<const ApplicationDirectories> dirs,
                             const aribtlv::storage::Resource &storage)
      : lease(b, sizeof(ApplicationResourceVersion) + 64), budget(std::move(b)),
        directories(std::move(dirs)),
        files(std::less<>{},
              aribtlv::storage::Allocator<resource_detail::Files::value_type>{storage}),
        nodes(aribtlv::storage::Allocator<resource_detail::Node>{storage}),
        indices(aribtlv::storage::Allocator<resource_detail::Index>{storage}) {}
};
} // namespace kirino::mmt
