// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "budget.hpp"
#include "dsmcc_parser.hpp"
#include <compare>
#include <map>
#include <tuple>

namespace kirino::broadcast {
struct ModuleKey {
  uint64_t source = 0, epoch = 0, request = 0, service = 0, generation = 0;
  uint32_t download = 0, transaction = 0;
  uint16_t pid = 0, module_id = 0;
  uint8_t component = 0, data_event = 0, version = 0;

  // A transaction-only DII update keeps the module, so identity excludes it.
  auto identity() const {
    return std::tie(source, epoch, request, service, generation, download, pid, module_id,
                    component, data_event, version);
  }

  bool operator==(const ModuleKey &other) const { return identity() == other.identity(); }

  auto operator<=>(const ModuleKey &other) const { return identity() <=> other.identity(); }
};

struct ModuleCompression {
  uint8_t method = 0;
  uint32_t original_size = 0;
};

struct CompletedModule {
  ModuleKey key;
  KirinoBroadcastStamp stamp{};
  ModuleInfo info;
  ComponentContext context;
  std::optional<uint64_t> completion_source_offset;
  std::vector<std::byte> wire;
  std::optional<ModuleCompression> compression;
  std::unique_ptr<BroadcastLease> lease;
};

struct ChangeSet {
  CarouselStatus status = CarouselStatus::incomplete;
  bool content_changed = false, progress_changed = false, state_changed = false;
  uint16_t module_id = 0;
  std::vector<uint16_t> changed_modules;
  std::shared_ptr<const CompletedModule> completed;
};

struct OwnedModuleProgress {
  ModuleAssemblyProgress value;
  std::unique_ptr<BroadcastLease> lease;
};

class Carousel {
  struct Block {
    std::vector<std::byte> bytes;
    std::unique_ptr<BroadcastLease> lease;
  };

  struct ModuleState {
    ModuleInfo info;
    uint32_t transaction_id = 0, download_id = 0;
    bool size_unknown = false, preserve_pending = false;
    std::optional<uint32_t> carousel_id;
    std::optional<uint8_t> component_id;
    uint16_t pid = 0;
    std::optional<uint64_t> source_offset, completion_source_offset;
    uint8_t data_event_id = 0;
    uint16_t block_size = 0;
    uint32_t expected_block_count = 0;
    uint8_t compression = 0xff;
    std::optional<uint32_t> original_size;
    std::map<uint32_t, Block> blocks;
    size_t bytes = 0;
    std::optional<CarouselCapacityEvidence> last_capacity;
    bool conflict = false, published = false;
    bool completion_capacity_failed = false, retry_after_dii_change = false;
    CarouselStatus last_status = CarouselStatus::incomplete;
    CarouselDiagnosticReason last_reason = CarouselDiagnosticReason::none;
    uint64_t generation = 0;
    std::shared_ptr<const CompletedModule> completed;
  };

  std::shared_ptr<BroadcastBudget> budget_;
  CarouselLimits limits_;
  std::vector<std::byte> accepted_dii_wire_;
  std::unique_ptr<BroadcastLease> accepted_dii_lease_;
  uint64_t cached_roster_revision_ = 0;
  std::optional<ComponentContext> scope_;
  std::map<uint16_t, ModuleState> modules_;
  std::unique_ptr<BroadcastLease> roster_lease_;
  ModuleListSnapshot module_list_;
  std::optional<uint16_t> pid_;
  std::optional<uint32_t> download_id_;
  size_t inflight_block_metadata_bytes_ = 0;
  size_t received_bytes_ = 0, received_block_count_ = 0;
  size_t retained_bytes_ = 0, completed_count_ = 0;
  uint64_t revision_ = 0, roster_revision_ = 0;
  uint64_t content_revision_ = 0, progress_revision_ = 0;
  bool gap_ = false;
  CarouselDiagnosticReason last_diagnostic_reason_ = CarouselDiagnosticReason::none;
  std::optional<CarouselCapacityEvidence> last_capacity_;
  CarouselStatus record_status(ModuleState &, CarouselStatus, CarouselDiagnosticReason,
                               std::optional<CarouselCapacityEvidence> = std::nullopt);
  CarouselStatus complete_module(ModuleState &, const ComponentContext &,
                                 const KirinoBroadcastStamp &);
  CarouselStatus accept_impl(const ParseResult &, const KirinoBroadcastStamp &, ChangeSet &);

  static size_t completion_cost(const ModuleState &module) {
    return sizeof(CompletedModule) + 128 + module.info.descriptor_bytes.capacity() * 3 +
           module.bytes;
  }

  static constexpr size_t received_block_node_metadata_cost() {
    return sizeof(std::pair<const uint32_t, Block>) + 4 * sizeof(void *) + 64;
  }

public:
  Carousel(std::shared_ptr<BroadcastBudget>, CarouselLimits = {});
  ChangeSet ingest(std::span<const std::byte>, const ComponentContext &,
                   const KirinoBroadcastStamp & = {});
  ChangeSet accept(const ParseResult &, const KirinoBroadcastStamp &);
  ChangeSet retry_completion(uint16_t, const KirinoBroadcastStamp &);

  void set_module_limit(size_t count) { limits_.max_modules = count; }

  void gap();
  void reset();

  const ModuleListSnapshot &module_list() const { return module_list_; }

  std::optional<ModuleKey> module_key(uint16_t module_id) const;
  OwnedModuleProgress progress(uint16_t module_id, size_t max_missing = 64) const;
  std::shared_ptr<const CompletedModule> completed(uint16_t module_id) const;

  bool conflicted(uint16_t id) const {
    auto found = modules_.find(id);
    return found != modules_.end() && found->second.conflict;
  }

  uint64_t content_revision() const { return content_revision_; }

  uint64_t progress_revision() const { return progress_revision_; }

  size_t completed_count() const { return completed_count_; }

  size_t received_bytes() const { return received_bytes_; }

  size_t received_blocks() const { return received_block_count_; }

  CarouselCapacityEvidence capacity() const {
    return last_capacity_.value_or(CarouselCapacityEvidence{});
  }

  CarouselDiagnosticReason reason() const { return last_diagnostic_reason_; }
};
} // namespace kirino::broadcast
