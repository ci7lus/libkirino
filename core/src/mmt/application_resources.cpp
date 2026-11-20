// SPDX-License-Identifier: MPL-2.0
#include "mmt/application_data.hpp"
#include "mmt/application_directory.hpp"
#include "mmt/utf8.hpp"
#include <algorithm>
#include <aribtlv/application_resources.hpp>
#include <condition_variable>
#include <deque>
#include <thread>

namespace kirino::mmt {
namespace {
constexpr size_t max_pair_bytes = 16 * 1024;
constexpr size_t max_jobs = 128;
constexpr size_t max_files = 4096;
constexpr size_t MiB = 1024 * 1024;

class ResourceStorage final : public std::pmr::memory_resource {
public:
  explicit ResourceStorage(size_t limit) : budget_(limit) {}

private:
  storage::RetainedBudget budget_;

  void *do_allocate(size_t size, size_t alignment) override {
    if (size > SIZE_MAX - 64 || !budget_.try_acquire(size + 64))
      throw std::bad_alloc{};
    try {
      return std::pmr::new_delete_resource()->allocate(size, alignment);
    } catch (...) {
      budget_.release(size + 64);
      throw;
    }
  }

  void do_deallocate(void *value, size_t size, size_t alignment) override {
    std::pmr::new_delete_resource()->deallocate(value, size, alignment);
    budget_.release(size + 64);
  }

  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
    return this == &other;
  }
};

template <class Table> struct Sections {
  std::vector<std::shared_ptr<const Table>> values;
  std::optional<uint8_t> version, previous;
  size_t bytes = 0, received = 0;

  void start(uint8_t next, uint8_t last) {
    previous = version;
    version = next;
    values.clear();
    values.resize(size_t(last) + 1);
    bytes = received = 0;
  }

  bool complete() const noexcept { return version && received == values.size(); }
};

struct Catalogue {
  std::vector<std::shared_ptr<const aribtlv::DataDirectoryTable>> directories;
  std::vector<std::shared_ptr<const aribtlv::DataAssetManagementTable>> management;
};

using Job = std::variant<Catalogue, aribtlv::DataUnit>;
using resource_detail::File;
using resource_detail::Files;
using resource_detail::Resource;

aribtlv::Limits assembler_limits() {
  aribtlv::Limits limits;
  limits.max_application_pending_units = max_jobs;
  limits.max_application_pending_bytes = 8 * MiB;
  limits.max_application_resources = max_files;
  return limits;
}

KirinoBytesView bytes(std::string_view value) noexcept {
  return {reinterpret_cast<const uint8_t *>(value.data()), value.size()};
}
} // namespace

namespace resource_detail {
bool valid_path(std::string_view path) {
  if (path.empty() || path.size() > max_path_bytes || path.find_first_of("?#:\\") != path.npos ||
      invalid_utf8(path) ||
      std::ranges::any_of(path, [](uint8_t c) { return c < 0x20 || c == 0x7f; }))
    return false;
  for (;;) {
    const auto slash = path.find('/');
    const auto part = path.substr(0, slash);
    if (part.empty() || part == "." || part == "..")
      return false;
    if (slash == path.npos)
      return true;
    path.remove_prefix(slash + 1);
  }
}

bool same_scope(const KirinoMMTApplicationResourceScope &a,
                const KirinoMMTApplicationResourceScope &b) noexcept {
  return a.collector_id == b.collector_id && a.request_revision == b.request_revision &&
         a.observation.source.value == b.observation.source.value &&
         a.observation.acquisition_epoch == b.observation.acquisition_epoch &&
         a.service.source.value == b.service.source.value && a.service.value == b.service.value &&
         a.dt_incarnation == b.dt_incarnation &&
         a.directory_incarnation == b.directory_incarnation &&
         a.directory_index == b.directory_index;
}

std::string full_path(std::string_view base, std::string_view path) {
  std::string full(base);
  if (!full.empty() && !full.ends_with('/'))
    full.push_back('/');
  full += path;
  const auto filename = full.find_last_of('/');
  for (size_t i = filename == full.npos ? 0 : filename + 1; i < full.size(); ++i)
    if (full[i] >= 'A' && full[i] <= 'Z')
      full[i] += 'a' - 'A';
  return full;
}
} // namespace resource_detail

using resource_detail::same_scope;
using resource_detail::valid_path;

KirinoStatus read_resource_version(const std::shared_ptr<const ApplicationResourceVersion> &version,
                                   const KirinoMMTApplicationResourceScope &scope,
                                   std::string_view path, KirinoMMTApplicationResourceResult &out) {
  if (!valid_path(path))
    return KIRINO_INVALID_DATA;
  if (!version || scope.directory_index >= version->directories->views.size() ||
      !same_scope(version->directories->views[scope.directory_index].scope, scope)) {
    out.status = KIRINO_MMT_APPLICATION_RESOURCE_STALE;
    return KIRINO_OK;
  }
  std::lock_guard lock(version->mutex);
  const auto &base = version->directories->bases[scope.directory_index];
  const auto full = resource_detail::full_path(base, path);
  const auto file = version->files.find(std::string_view(full));
  if (file == version->files.end() || file->second.directory != scope.directory_index) {
    out.status = version->remaining_indices ? KIRINO_MMT_APPLICATION_RESOURCE_PENDING
                                            : KIRINO_MMT_APPLICATION_RESOURCE_ABSENT;
  } else if (auto *resource = file->second.resource.get()) {
    kirino_mmt_application_resource_retain(resource);
    out = {KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE, resource};
  } else {
    out.status = file->second.limited ? KIRINO_MMT_APPLICATION_RESOURCE_LIMITED
                                      : KIRINO_MMT_APPLICATION_RESOURCE_PENDING;
  }
  if (version->limited && out.status == KIRINO_MMT_APPLICATION_RESOURCE_PENDING)
    out.status = KIRINO_MMT_APPLICATION_RESOURCE_LIMITED;
  return KIRINO_OK;
}

bool resource_version_current(const std::shared_ptr<const ApplicationResourceVersion> &version,
                              const KirinoMMTApplicationResourceReceipt &receipt) noexcept {
  if (!version || receipt.scope.directory_index >= version->directories->views.size() ||
      !same_scope(version->directories->views[receipt.scope.directory_index].scope, receipt.scope))
    return false;
  std::lock_guard lock(version->mutex);
  return std::ranges::any_of(version->files, [&](const auto &entry) {
    return entry.second.directory == receipt.scope.directory_index && entry.second.resource &&
           entry.second.resource->view.receipt.file_incarnation == receipt.file_incarnation;
  });
}

class ApplicationResources::Impl {
public:
  KirinoMMTApplicationData &owner;
  const aribtlv::storage::Resource input_storage = std::make_shared<ResourceStorage>(24 * MiB);
  const aribtlv::storage::Resource work_storage = std::make_shared<ResourceStorage>(32 * MiB);
  const aribtlv::storage::Resource directory_storage = std::make_shared<ResourceStorage>(2 * MiB);
  const std::shared_ptr<storage::RetainedBudget> retained;
  std::shared_ptr<const ApplicationDirectories> directories;
  KirinoStatus status = KIRINO_OK;

  explicit Impl(KirinoMMTApplicationData &data, size_t max_bytes)
      : owner(data),
        retained(std::make_shared<storage::RetainedBudget>(max_bytes ? max_bytes : 32 * MiB)) {}

  ~Impl() { stop(); }

  void stop() noexcept {
    {
      std::lock_guard lock(owner.mutex_);
      stopping = true;
      ready.notify_one();
    }
    if (worker.joinable())
      worker.join();
  }

  void reset(KirinoStatus next) noexcept {
    retire(next);
    session.reset();
    previous_session.reset();
    input_floor = 0;
    ddmt = {};
    damt = {};
  }

  void lose(KirinoStatus next) noexcept {
    const bool changed = directories || status != next;
    reset(next);
    if (changed)
      owner.publish(KIRINO_MMT_APPLICATION_DIRECTORY);
  }

  template <class Table> void section(const Table &table, size_t size, Sections<Table> &set) {
    if (!session || *session != table.session_id) {
      if (session) {
        if (previous_session == table.session_id && !(ddmt.complete() && damt.complete()))
          return;
        const auto previous = session;
        const bool published = directories || status != KIRINO_OK;
        reset(KIRINO_OK);
        previous_session = previous;
        input_floor = table.input_offset;
        if (published)
          owner.publish(KIRINO_MMT_APPLICATION_DIRECTORY);
      }
      session = table.session_id;
    }
    if (set.version != table.version) {
      if (set.previous == table.version && !set.complete())
        return;
      if (set.version) {
        const bool published = directories || status != KIRINO_OK;
        retire(KIRINO_OK);
        input_floor = std::max(input_floor, table.input_offset);
        if (published)
          owner.publish(KIRINO_MMT_APPLICATION_DIRECTORY);
      }
      set.start(table.version, table.last_section_number);
    }
    if (size_t(table.last_section_number) + 1 != set.values.size() ||
        table.section_number >= set.values.size() || set.values[table.section_number])
      return;
    if (size > max_pair_bytes - ddmt.bytes - damt.bytes) {
      lose(KIRINO_LIMIT);
      return;
    }
    {
      aribtlv::storage::Scope allocation(input_storage);
      set.values[table.section_number] = aribtlv::storage::make_shared<Table>(table);
    }
    set.bytes += size;
    ++set.received;
    if (ddmt.complete() && damt.complete())
      queue(Catalogue{ddmt.values, damt.values});
  }

  void enqueue(const aribtlv::DataDirectoryTable &table, size_t size) {
    section(table, size, ddmt);
  }

  void enqueue(const aribtlv::DataAssetManagementTable &table, size_t size) {
    section(table, size, damt);
  }

  void enqueue(aribtlv::DataUnit &&unit) {
    if (unit.input_offset >= input_floor)
      queue(std::move(unit));
  }

  std::shared_ptr<ApplicationResourceVersion> version;

  KirinoStatus read(const KirinoMMTApplicationResourceScope &scope, std::string_view path,
                    KirinoMMTApplicationResourceResult &out) const {
    if (!valid_path(path))
      return KIRINO_INVALID_DATA;
    if (!current(scope)) {
      out.status = KIRINO_MMT_APPLICATION_RESOURCE_STALE;
      return KIRINO_OK;
    }
    return read_resource_version(version, scope, path, out);
  }

  bool is_current(const KirinoMMTApplicationResourceReceipt &receipt) const noexcept {
    return current(receipt.scope) && resource_version_current(version, receipt);
  }

private:
  friend class ApplicationResources;
  struct Assembly;
  Sections<aribtlv::DataDirectoryTable> ddmt;
  Sections<aribtlv::DataAssetManagementTable> damt;
  std::optional<uint8_t> session, previous_session;
  size_t remaining_indices = 0;
  uint64_t generation = 1, file_incarnation = 0, input_floor = 0;
  std::deque<Job> jobs;
  std::condition_variable ready;
  std::thread worker;
  bool stopping = false;

  bool current(const KirinoMMTApplicationResourceScope &scope) const noexcept {
    return owner.table_ && owner.accepts_resource_input() && directories &&
           scope.directory_index < directories->views.size() &&
           same_scope(directories->views[scope.directory_index].scope, scope);
  }

  void retire(KirinoStatus next) noexcept {
    ++generation;
    directories.reset();
    remaining_indices = 0;
    version.reset();
    jobs.clear();
    status = next;
    ready.notify_one();
  }

  void queue(Job &&job) {
    if (jobs.size() == max_jobs) {
      lose(KIRINO_LIMIT);
      return;
    }
    if (!worker.joinable())
      worker = std::thread([this] { run(); });
    jobs.push_back(std::move(job));
    ready.notify_one();
  }

  void run() noexcept;

  bool publish_catalogue(uint64_t revision, const aribtlv::ApplicationResourceCatalogueView &view) {
    aribtlv::storage::Scope allocation(directory_storage);
    auto result = aribtlv::storage::make_shared<ApplicationDirectories>();
    result->bases.reserve(view.directories.size());
    result->views.resize(view.directories.size());
    size_t indices = 0;
    for (const auto &directory : view.directories) {
      auto base = std::string_view(directory.base_path);
      if (base.ends_with('/'))
        base.remove_suffix(1);
      if (!directory.base_path.empty() && !valid_path(base))
        return false;
      result->bases.push_back(directory.base_path);
    }
    for (const auto &asset : view.management)
      indices += asset.mpus.size();
    {
      std::lock_guard lock(owner.mutex_);
      if (stopping || revision != generation)
        return false;
      result->completion_offset = owner.input_end_;
      for (size_t i = 0; i < result->views.size(); ++i) {
        result->views[i] = {{owner.id_, owner.request_, owner.observation_, owner.service_,
                             owner.dt_incarnation_, owner.sequence_ + 1, i},
                            bytes(result->bases[i])};
      }
      auto next = std::make_shared<ApplicationResourceVersion>(owner.budget_, result, work_storage);
      std::map<uint16_t, size_t> roots, nodes;
      for (size_t i = 0; i < view.directories.size(); ++i)
        for (const auto &node : view.directories[i].directories)
          roots.emplace(node.node_tag, i);
      next->nodes.reserve(view.directory_nodes.size());
      for (const auto &node : view.directory_nodes) {
        const auto root = roots.find(node.node_tag);
        if (root == roots.end() || (!node.path.empty() && !valid_path(node.path)))
          return false;
        auto base = std::string_view(result->bases[root->second]);
        if (base.ends_with('/'))
          base.remove_suffix(1);
        if (!base.empty() && node.path != base &&
            (!node.path.starts_with(base) || node.path.size() <= base.size() ||
             node.path[base.size()] != '/'))
          return false;
        nodes.emplace(node.node_tag, next->nodes.size());
        next->nodes.push_back(
            {root->second, node.node_tag,
             aribtlv::storage::String(node.path.begin(), node.path.end(),
                                      aribtlv::storage::Allocator<char>{work_storage})});
      }
      next->indices.reserve(view.expected_indices.size());
      for (const auto &index : view.expected_indices) {
        const auto node = nodes.find(index.directory_node_tag);
        if (node == nodes.end())
          return false;
        next->indices.push_back({index.component_tag, index.mpu_sequence_number, node->second});
      }
      if (next->indices.size() != indices || next->nodes.size() != roots.size())
        return false;
      version = std::move(next);
      directories = std::move(result);
      remaining_indices = indices;
      version->remaining_indices = indices;
      status = KIRINO_OK;
      owner.publish(KIRINO_MMT_APPLICATION_DIRECTORY);
    }
    owner.signal_update();
    return true;
  }

  void publish_index(uint64_t revision, size_t directory,
                     const aribtlv::ApplicationResourceIndexView &view) {
    Files additions;
    for (const auto &file : view.files) {
      if (!valid_path(file.path))
        throw api::Error{KIRINO_INVALID_DATA};
      additions.emplace(file.path, File{directory, view.component_tag, view.mpu_sequence_number,
                                        file.item_id, file.version});
    }
    {
      std::lock_guard lock(owner.mutex_);
      if (stopping || revision != generation || !directories)
        return;
      std::lock_guard resource_lock(version->mutex);
      const auto expected =
          std::find_if(version->indices.begin(), version->indices.end(), [&](const auto &index) {
            return index.component == view.component_tag && index.mpu == view.mpu_sequence_number;
          });
      if (expected == version->indices.end() ||
          version->nodes[expected->node].tag != view.directory_node_tag ||
          version->nodes[expected->node].directory != directory)
        throw api::Error{KIRINO_INVALID_DATA};
      if (expected->received)
        return;
      if (additions.size() > max_files - version->files.size())
        throw api::Error{KIRINO_LIMIT};
      version->files.merge(additions);
      expected->received = true;
      --remaining_indices;
      version->remaining_indices = remaining_indices;
      ++version->revision;
    }
    owner.signal_update();
  }

  bool publish_file(uint64_t revision, const aribtlv::ApplicationResource &value) {
    const auto required =
        sizeof(KirinoMMTApplicationResource) + 64 + value.content_type.size() + value.data.size();
    {
      std::lock_guard lock(owner.mutex_);
      if (stopping || revision != generation)
        return false;
      while (owner.count_ && retained->available() < required)
        owner.evict();
    }
    Resource body;
    const auto result = api::boundary([&] {
      storage::RetainedLease lease(retained, required);
      body.reset(new KirinoMMTApplicationResource, kirino_mmt_application_resource_release);
      body->lease = std::move(lease);
      body->content_type.assign(value.content_type.data(), value.content_type.size());
      body->body.assign(value.data.begin(), value.data.end());
      return KIRINO_OK;
    });
    {
      std::lock_guard lock(owner.mutex_);
      if (stopping || revision != generation || !directories)
        return false;
      std::lock_guard resource_lock(version->mutex);
      const auto found = version->files.find(std::string_view(value.path));
      if (found == version->files.end())
        return false;
      auto &file = found->second;
      if (file.component != value.component_tag || file.mpu != value.mpu_sequence_number ||
          file.item != value.item_id || file.version != value.version)
        return false;
      if (result == KIRINO_OK) {
        const auto scope = directories->views[file.directory].scope;
        body->view = {{scope, ++file_incarnation},
                      bytes(body->content_type),
                      {body->body.data(), body->body.size()}};
        file.resource = std::move(body);
        file.limited = false;
      } else {
        file.limited = true;
      }
      ++version->revision;
    }
    owner.signal_update();
    return result == KIRINO_OK;
  }

  void note_limit(uint64_t revision) {
    {
      std::lock_guard lock(owner.mutex_);
      if (stopping || revision != generation || status == KIRINO_LIMIT)
        return;
      status = KIRINO_LIMIT;
      if (version) {
        std::lock_guard resource_lock(version->mutex);
        version->limited = true;
        ++version->revision;
      }
      owner.publish(KIRINO_MMT_APPLICATION_DIRECTORY);
    }
    owner.signal_update();
  }
};

struct ApplicationResources::Impl::Assembly final : aribtlv::ApplicationResourceSink {
  Impl &owner;
  uint64_t revision;
  bool accepted = false;
  std::map<uint16_t, size_t> directory_index;
  aribtlv::ApplicationResourceAssembler assembler{*this, assembler_limits(),
                                                  aribtlv::ApplicationResourcePolicy::Bs4k};

  Assembly(Impl &resources, uint64_t generation) : owner(resources), revision(generation) {}

  void onApplicationResourceCatalogue(
      const aribtlv::ApplicationResourceCatalogueView &catalogue) override {
    for (size_t i = 0; i < catalogue.directories.size(); ++i)
      for (const auto &node : catalogue.directories[i].directories)
        directory_index.emplace(node.node_tag, i);
    accepted = owner.publish_catalogue(revision, catalogue);
  }

  void onApplicationResourceIndex(const aribtlv::ApplicationResourceIndexView &index) override {
    if (accepted)
      owner.publish_index(revision, directory_index.at(index.directory_node_tag), index);
  }

  bool onBs4kApplicationResource(aribtlv::ApplicationResource &&file) override {
    return accepted && owner.publish_file(revision, file);
  }

  void onApplicationResourceError(const aribtlv::Error &error) override {
    if (error.code == aribtlv::ErrorCode::ResourceLimit)
      owner.note_limit(revision);
  }
};

void ApplicationResources::Impl::run() noexcept {
  aribtlv::storage::Scope allocation(work_storage);
  std::unique_ptr<Assembly> assembly;
  uint64_t revision = 0;
  for (;;) {
    std::unique_lock lock(owner.mutex_);
    ready.wait(lock, [&] { return stopping || revision != generation || !jobs.empty(); });
    if (stopping)
      return;
    if (revision != generation) {
      revision = generation;
      lock.unlock();
      assembly.reset();
      continue;
    }
    auto job = std::move(jobs.front());
    jobs.pop_front();
    lock.unlock();
    const auto result = api::boundary([&] {
      if (!assembly)
        assembly = std::make_unique<Assembly>(*this, revision);
      if (const auto *catalogue = std::get_if<Catalogue>(&job)) {
        for (const auto &table : catalogue->directories)
          assembly->assembler.onDataDirectoryTable(*table);
        for (const auto &table : catalogue->management)
          assembly->assembler.onDataAssetManagementTable(*table);
        if (!assembly->accepted)
          return KIRINO_INVALID_DATA;
      } else {
        assembly->assembler.onDataUnit(std::get<aribtlv::DataUnit>(job));
      }
      return KIRINO_OK;
    });
    if (result == KIRINO_OK)
      continue;
    lock.lock();
    if (stopping || revision != generation)
      continue;
    const auto sequence = owner.sequence_;
    lose(result == KIRINO_NO_MEMORY ? KIRINO_LIMIT : result);
    const bool changed = sequence != owner.sequence_;
    lock.unlock();
    if (changed)
      owner.signal_update();
  }
}

ApplicationResources::ApplicationResources(KirinoMMTApplicationData &owner, size_t max_bytes)
    : impl_(std::make_unique<Impl>(owner, max_bytes)) {}

ApplicationResources::~ApplicationResources() = default;

void ApplicationResources::stop() noexcept { impl_->stop(); }

aribtlv::storage::Resource ApplicationResources::storage() const noexcept {
  return impl_->input_storage;
}

const std::shared_ptr<const ApplicationDirectories> &
ApplicationResources::directories() const noexcept {
  return impl_->directories;
}

KirinoStatus ApplicationResources::status() const noexcept { return impl_->status; }

std::shared_ptr<const ApplicationResourceVersion> ApplicationResources::snapshot() const noexcept {
  return impl_->version;
}

void ApplicationResources::reset(KirinoStatus status) noexcept { impl_->reset(status); }

void ApplicationResources::enqueue(const aribtlv::DataDirectoryTable &table, size_t size) {
  impl_->enqueue(table, size);
}

void ApplicationResources::enqueue(const aribtlv::DataAssetManagementTable &table, size_t size) {
  impl_->enqueue(table, size);
}

void ApplicationResources::enqueue(aribtlv::DataUnit &&unit) { impl_->enqueue(std::move(unit)); }

void ApplicationResources::lose(KirinoStatus status) noexcept { impl_->lose(status); }

KirinoStatus ApplicationResources::read(const KirinoMMTApplicationResourceScope &scope,
                                        std::string_view path,
                                        KirinoMMTApplicationResourceResult &out) const {
  return impl_->read(scope, path, out);
}

bool ApplicationResources::is_current(
    const KirinoMMTApplicationResourceReceipt &receipt) const noexcept {
  return impl_->is_current(receipt);
}

KirinoStatus ApplicationResources::directory(const KirinoMMTApplicationResourceScope &scope,
                                             std::string_view prefix,
                                             KirinoMMTApplicationDirectoryResult &out) const {
  if (!impl_->current(scope))
    return read_directory_version({}, scope, prefix, out);
  return read_directory_version(impl_->version, scope, prefix, out);
}

KirinoStatus
ApplicationResources::cache_directory(const KirinoMMTApplicationResourceScope &scope,
                                      std::string_view prefix,
                                      KirinoMMTApplicationDirectoryCacheResult &out) const {
  if (!impl_->current(scope))
    return cache_directory_version({}, scope, prefix, out);
  return cache_directory_version(impl_->version, scope, prefix, out);
}

bool ApplicationResources::is_current(
    const KirinoMMTApplicationDirectorySnapshot &proof) const noexcept {
  return impl_->current(proof.view.scope) && directory_version_current(impl_->version, proof);
}
} // namespace kirino::mmt
