// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_directory.h"
#include <aribtlv/allocation.hpp>

namespace aribtlv {
struct DataDirectoryTable;
struct DataAssetManagementTable;
struct DataUnit;
} // namespace aribtlv

namespace kirino::mmt {
struct ApplicationResourceVersion;
KirinoStatus read_resource_version(const std::shared_ptr<const ApplicationResourceVersion> &,
                                   const KirinoMMTApplicationResourceScope &, std::string_view,
                                   KirinoMMTApplicationResourceResult &);
bool resource_version_current(const std::shared_ptr<const ApplicationResourceVersion> &,
                              const KirinoMMTApplicationResourceReceipt &) noexcept;

struct ApplicationDirectories {
  uint64_t completion_offset = 0;
  aribtlv::storage::Vector<aribtlv::storage::String> bases;
  aribtlv::storage::Vector<KirinoMMTApplicationDirectoryView> views;
};

// The collector mutex guards queued input and publication. The worker owns
// the assembler and never holds that mutex while expanding a body.
class ApplicationResources {
public:
  ApplicationResources(KirinoMMTApplicationData &, size_t max_resource_bytes);
  ~ApplicationResources();
  void stop() noexcept;
  aribtlv::storage::Resource storage() const noexcept;
  const std::shared_ptr<const ApplicationDirectories> &directories() const noexcept;
  KirinoStatus status() const noexcept;
  std::shared_ptr<const ApplicationResourceVersion> snapshot() const noexcept;

  void reset(KirinoStatus = KIRINO_OK) noexcept;
  void enqueue(const aribtlv::DataDirectoryTable &, size_t);
  void enqueue(const aribtlv::DataAssetManagementTable &, size_t);
  void enqueue(aribtlv::DataUnit &&);
  void lose(KirinoStatus) noexcept;

  KirinoStatus read(const KirinoMMTApplicationResourceScope &, std::string_view path,
                    KirinoMMTApplicationResourceResult &) const;
  bool is_current(const KirinoMMTApplicationResourceReceipt &) const noexcept;
  KirinoStatus directory(const KirinoMMTApplicationResourceScope &, std::string_view,
                         KirinoMMTApplicationDirectoryResult &) const;
  KirinoStatus cache_directory(const KirinoMMTApplicationResourceScope &, std::string_view,
                               KirinoMMTApplicationDirectoryCacheResult &) const;
  bool is_current(const KirinoMMTApplicationDirectorySnapshot &) const noexcept;

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace kirino::mmt
