// SPDX-License-Identifier: MPL-2.0
#include "carousel.hpp"
#include "api/monotonic_id.hpp"
#include "si/si_work.hpp"
#include <algorithm>
#include <tuple>

namespace kirino::broadcast {
namespace {
std::atomic<uint64_t> next_module_generation{1};

bool retryable_completion_capacity_reason(CarouselDiagnosticReason reason) noexcept {
  switch (reason) {
  case CarouselDiagnosticReason::working_byte_limit:
  case CarouselDiagnosticReason::retained_byte_limit:
  case CarouselDiagnosticReason::retained_metadata_limit:
  case CarouselDiagnosticReason::resource_count_limit:
  case CarouselDiagnosticReason::entity_metadata_limit:
  case CarouselDiagnosticReason::entity_header_limit:
  case CarouselDiagnosticReason::multipart_part_limit:
  case CarouselDiagnosticReason::entity_depth_limit:
    return true;
  default:
    return false;
  }
}

bool same_dii_content(const ModuleListSnapshot &lhs, const ModuleListSnapshot &rhs) noexcept {
  if (!lhs.has_dii || !rhs.has_dii || lhs.pid != rhs.pid || lhs.component_id != rhs.component_id ||
      lhs.carousel_id != rhs.carousel_id || lhs.data_event_id != rhs.data_event_id ||
      lhs.download_id != rhs.download_id || lhs.transaction_id != rhs.transaction_id ||
      lhs.block_size != rhs.block_size ||
      lhs.private_descriptor_bytes != rhs.private_descriptor_bytes ||
      lhs.return_to_entry_flag != rhs.return_to_entry_flag ||
      lhs.modules.size() != rhs.modules.size())
    return false;
  for (std::size_t index = 0; index < lhs.modules.size(); ++index) {
    const auto &left = lhs.modules[index];
    const auto &right = rhs.modules[index];
    if (left.module_id != right.module_id || left.module_version != right.module_version ||
        left.module_size != right.module_size || left.descriptor_bytes != right.descriptor_bytes)
      return false;
  }
  return true;
}

CarouselCapacityEvidence capacity_evidence(std::size_t observed, std::size_t projected,
                                           std::size_t limit) noexcept {
  return {static_cast<std::uint64_t>(observed), static_cast<std::uint64_t>(projected),
          static_cast<std::uint64_t>(limit)};
}

std::size_t saturated_add(std::size_t lhs, std::size_t rhs) noexcept {
  return rhs > std::numeric_limits<std::size_t>::max() - lhs
             ? std::numeric_limits<std::size_t>::max()
             : lhs + rhs;
}

bool parse_descriptors(std::span<const std::byte> wire, uint8_t &method,
                       std::optional<uint32_t> &size, std::optional<std::string> *type = nullptr,
                       std::optional<std::string> *name = nullptr) {
  return parse_module_descriptors(wire, method, size, type, name);
}
} // namespace

Carousel::Carousel(std::shared_ptr<BroadcastBudget> budget, CarouselLimits limits)
    : budget_(std::move(budget)), limits_(limits) {}

void Carousel::gap() {
  if (module_list_.has_dii)
    ++content_revision_;
  modules_.clear();
  roster_lease_.reset();
  received_bytes_ = received_block_count_ = inflight_block_metadata_bytes_ = 0;
  retained_bytes_ = completed_count_ = 0;
  download_id_.reset();
  module_list_ = {};
  module_list_.dii_state = BMLDIIState::reset_after_gap;
  module_list_.gap = gap_ = true;
  ++progress_revision_;
}

void Carousel::reset() {
  gap();
  module_list_ = {};
  gap_ = false;
  pid_.reset();
}

ChangeSet Carousel::ingest(std::span<const std::byte> wire, const ComponentContext &context,
                           const KirinoBroadcastStamp &stamp) {
  try {
    auto scope_key = [](const ComponentContext &c) {
      return std::tuple{c.observation.source.value,
                        c.observation.acquisition_epoch,
                        c.request_revision,
                        c.service.value,
                        c.pid,
                        c.component_id,
                        c.carousel_id,
                        c.data_event_id};
    };
    if (!context.continuity_gap && !gap_ && scope_ && scope_key(*scope_) == scope_key(context) &&
        module_list_.dii_state == BMLDIIState::accepted &&
        cached_roster_revision_ == roster_revision_ && !accepted_dii_wire_.empty() &&
        wire.size() == accepted_dii_wire_.size()) {
      const auto mismatch = std::mismatch(wire.begin(), wire.end(), accepted_dii_wire_.begin());
      kirino::analysis::count_work(kirino::analysis::Work::cache_equal_items);
      kirino::analysis::count_work(kirino::analysis::Work::cache_equal_bytes,
                                   size_t(mismatch.first - wire.begin()) +
                                       (mismatch.first != wire.end()));
      if (mismatch.first == wire.end()) {
        last_diagnostic_reason_ = CarouselDiagnosticReason::duplicate;
        ChangeSet duplicate;
        duplicate.status = CarouselStatus::accepted;
        return duplicate;
      }
    }
    if (wire.size() > limits_.max_section_bytes) {
      ParseResult rejected;
      rejected.context = context;
      rejected.status = CarouselStatus::capacity_exceeded;
      return accept(rejected, stamp);
    }
    auto work = budget_->reserve(sizeof(ParseResult) + 512 + wire.size() * 24);
    auto result = accept(parse_dsmcc(wire, context, limits_, PayloadOwnership::borrowed), stamp);
    if (!wire.empty() && wire.front() == std::byte{0x3b} &&
        result.status == CarouselStatus::accepted) {
      try {
        auto lease = budget_->reserve(sizeof(accepted_dii_wire_) + wire.size());
        lease->commit_metadata(sizeof(accepted_dii_wire_) + wire.size());
        std::vector<std::byte> copied(wire.begin(), wire.end());
        accepted_dii_wire_ = std::move(copied);
        accepted_dii_lease_ = std::move(lease);
        cached_roster_revision_ = roster_revision_;
      } catch (const api::Error &error) {
        if (error.status != KIRINO_LIMIT)
          throw;
      }
    }
    return result;
  } catch (const api::Error &e) {
    if (e.status != KIRINO_LIMIT)
      throw;
    last_diagnostic_reason_ = CarouselDiagnosticReason::working_byte_limit;
    gap_ = module_list_.gap = true;
    ChangeSet change;
    change.status = CarouselStatus::capacity_exceeded;
    return change;
  }
}

ChangeSet Carousel::accept(const ParseResult &parsed, const KirinoBroadcastStamp &stamp) {
  auto before_content = content_revision_, before_progress = progress_revision_;
  auto before_state = std::tuple{module_list_.dii_state, gap_};
  ChangeSet change;
  try {
    change.status = accept_impl(parsed, stamp, change);
  } catch (const api::Error &e) {
    if (e.status != KIRINO_LIMIT)
      throw;
    gap_ = module_list_.gap = true;
    last_diagnostic_reason_ = CarouselDiagnosticReason::working_byte_limit;
    change.status = CarouselStatus::capacity_exceeded;
  }
  if (parsed.message.ddb) {
    change.module_id = parsed.message.ddb->module_id;
    if (change.status == CarouselStatus::complete)
      change.completed = completed(change.module_id);
  }
  change.content_changed = before_content != content_revision_;
  change.progress_changed = before_progress != progress_revision_;
  change.state_changed = before_state != std::tuple{module_list_.dii_state, gap_};
  return change;
}

std::optional<ModuleKey> Carousel::module_key(uint16_t id) const {
  auto found = modules_.find(id);
  if (!scope_ || found == modules_.end())
    return std::nullopt;
  const auto &c = *scope_;
  const auto &m = found->second;
  return ModuleKey{c.observation.source.value,
                   c.observation.acquisition_epoch,
                   c.request_revision,
                   c.service.value,
                   m.generation,
                   m.download_id,
                   m.transaction_id,
                   m.pid,
                   m.info.module_id,
                   m.component_id.value_or(0),
                   m.data_event_id,
                   m.info.module_version};
}

CarouselStatus Carousel::accept_impl(const ParseResult &parsed, const KirinoBroadcastStamp &stamp,
                                     ChangeSet &change) {
  const auto &context = parsed.context;
  auto scope_key = [](const ComponentContext &c) {
    return std::tuple{c.observation.source.value,
                      c.observation.acquisition_epoch,
                      c.service.value,
                      c.request_revision,
                      c.pid,
                      c.component_id,
                      c.carousel_id};
  };
  if (scope_ && scope_key(*scope_) != scope_key(context))
    return CarouselStatus::stale;
  if (!scope_ && parsed.status == CarouselStatus::accepted)
    scope_ = context;
  const auto &message = parsed.message;
  const auto section_size = parsed.wire_size;
  last_diagnostic_reason_ = CarouselDiagnosticReason::none;
  last_capacity_.reset();
  const bool effective_gap = context.continuity_gap || (pid_ && *pid_ != context.pid);
  if (effective_gap)
    gap();
  pid_ = context.pid;
  if (parsed.status != CarouselStatus::accepted) {
    last_diagnostic_reason_ = message.diagnostic_reason;
    if (parsed.table_id == 0x3b) {
      module_list_.dii_state = BMLDIIState::rejected;
      gap_ = module_list_.gap = true;
    }
    return parsed.status;
  }
  if (message.kind == CarouselMessageKind::dii && message.dii) {
    // A rejected replacement must leave the last accepted roster readable
    // while making its freshness explicit. Successful commit below replaces
    // this tentative state atomically.
    module_list_.dii_state = BMLDIIState::rejected;
    module_list_.gap = true;
    gap_ = true;
    module_list_.revision = revision_ + 1u;
    if (revision_ != std::numeric_limits<std::uint64_t>::max())
      ++revision_;
    last_diagnostic_reason_ = CarouselDiagnosticReason::incomplete;
    const auto &dii = *message.dii;
    const auto capacity_failure = [this](CarouselDiagnosticReason reason, std::size_t observed,
                                         std::size_t projected, std::size_t limit) noexcept {
      gap_ = true;
      module_list_.gap = true;
      last_diagnostic_reason_ = reason;
      last_capacity_ = capacity_evidence(observed, projected, limit);
      return CarouselStatus::capacity_exceeded;
    };
    const auto malformed_dii = [this]() noexcept {
      last_diagnostic_reason_ = CarouselDiagnosticReason::malformed;
      return CarouselStatus::malformed;
    };
    // DII describes what may arrive. Its aggregate advertised bytes and
    // block count do not reserve payload storage; only this bounded
    // metadata staging and the temporary parser work are charged here.
    const auto parser_work = section_size * 2u + sizeof(DownloadInfo);
    auto current_work = saturated_add(received_bytes_, inflight_block_metadata_bytes_);
    current_work = saturated_add(current_work, retained_bytes_);
    const auto projected_work = saturated_add(current_work, parser_work);
    if (projected_work > limits_.max_working_bytes)
      return capacity_failure(CarouselDiagnosticReason::working_byte_limit, current_work,
                              projected_work, limits_.max_working_bytes);

    std::size_t staged_roster_metadata = saturated_add(section_size * 2u, sizeof(DownloadInfo));
    staged_roster_metadata =
        saturated_add(staged_roster_metadata, dii.private_descriptor_bytes.size());
    staged_roster_metadata =
        saturated_add(staged_roster_metadata, dii.modules.size() * sizeof(ModuleInfo));
    for (const auto &info : dii.modules) {
      kirino::analysis::count_work(kirino::analysis::Work::roster_visits);
      staged_roster_metadata = saturated_add(staged_roster_metadata,
                                             info.descriptor_bytes.size() * 3u +
                                                 sizeof(ModuleState) + sizeof(ModuleInfo) + 512u);
    }
    std::size_t old_roster_metadata = module_list_.private_descriptor_bytes.size() +
                                      module_list_.modules.size() * sizeof(ModuleInfo);
    for (const auto &info : module_list_.modules) {
      old_roster_metadata = saturated_add(old_roster_metadata, info.descriptor_bytes.size());
      old_roster_metadata =
          saturated_add(old_roster_metadata, info.declared_type ? info.declared_type->size() : 0u);
      old_roster_metadata =
          saturated_add(old_roster_metadata, info.declared_name ? info.declared_name->size() : 0u);
    }
    for (const auto &[id, module] : modules_) {
      (void)id;
      auto cost = sizeof(ModuleState) + sizeof(ModuleInfo) + module.info.descriptor_bytes.size();
      cost =
          saturated_add(cost, module.info.declared_type ? module.info.declared_type->size() : 0u);
      cost =
          saturated_add(cost, module.info.declared_name ? module.info.declared_name->size() : 0u);
      old_roster_metadata = saturated_add(old_roster_metadata, cost);
    }
    const auto observed_roster_metadata = old_roster_metadata;
    const auto projected_roster_metadata =
        saturated_add(old_roster_metadata, staged_roster_metadata);
    if (projected_roster_metadata > limits_.max_roster_metadata_bytes)
      return capacity_failure(CarouselDiagnosticReason::roster_metadata_limit,
                              observed_roster_metadata, projected_roster_metadata,
                              limits_.max_roster_metadata_bytes);
    auto staged_lease = budget_->reserve(staged_roster_metadata);
    std::map<std::uint16_t, ModuleState> replacement;
    ModuleListSnapshot next_module_list;
    std::uint8_t shared_compression = 0xff;
    std::optional<std::uint32_t> shared_original_size;
    if (!parse_descriptors(dii.private_descriptor_bytes, shared_compression, shared_original_size))
      return malformed_dii();
    next_module_list.return_to_entry_flag = dii.return_to_entry_flag;
    next_module_list.has_dii = true;
    next_module_list.dii_state = BMLDIIState::accepted;
    next_module_list.component_id = context.component_id;
    next_module_list.pid = context.pid;
    next_module_list.carousel_id = context.carousel_id;
    next_module_list.source_offset = context.source_offset;
    next_module_list.data_event_id = dii.data_event_id;
    next_module_list.download_id = dii.download_id;
    next_module_list.transaction_id = dii.transaction_id;
    next_module_list.block_size = dii.block_size;
    next_module_list.private_descriptor_bytes = dii.private_descriptor_bytes;
    kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes,
                                 dii.private_descriptor_bytes.size());
    next_module_list.modules = dii.modules;
    kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copies,
                                 dii.modules.size());
    for (const auto &info : dii.modules)
      kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes,
                                   module_info_copy_bytes(info));
    std::sort(
        next_module_list.modules.begin(), next_module_list.modules.end(),
        [](const ModuleInfo &lhs, const ModuleInfo &rhs) { return lhs.module_id < rhs.module_id; });
    const bool dii_content_changed = !same_dii_content(module_list_, next_module_list);
    std::size_t unknown_size_count = 0;
    bool preserved_conflict = false;
    for (const auto &info : dii.modules) {
      kirino::analysis::count_work(kirino::analysis::Work::roster_visits);
      std::uint8_t compression = 0xff;
      std::optional<std::uint32_t> original_size;
      ModuleInfo observed_info = info;
      kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copies);
      kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes,
                                   module_info_copy_bytes(info));
      const bool valid_descriptors =
          parse_descriptors(info.descriptor_bytes, compression, original_size,
                            &observed_info.declared_type, &observed_info.declared_name);
      kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes,
                                   module_info_copy_bytes(observed_info) -
                                       module_info_copy_bytes(info));
      if (!valid_descriptors)
        return malformed_dii();
      if (!original_size) {
        compression = shared_compression;
        original_size = shared_original_size;
      }
      ModuleState state;
      state.info = std::move(observed_info);
      state.transaction_id = dii.transaction_id;
      state.download_id = dii.download_id;
      state.block_size = dii.block_size;
      state.carousel_id = context.carousel_id;
      state.component_id = context.component_id;
      state.pid = context.pid;
      state.source_offset = context.source_offset;
      state.data_event_id = dii.data_event_id;
      state.compression = compression;
      state.original_size = original_size;
      state.last_status = CarouselStatus::incomplete;
      state.last_reason = info.module_size == 0 ? CarouselDiagnosticReason::unknown_size
                                                : CarouselDiagnosticReason::incomplete;
      if (info.module_size == 0) {
        state.size_unknown = true;
        ++unknown_size_count;
        const auto previous = modules_.find(info.module_id);
        const bool can_preserve =
            !effective_gap && previous != modules_.end() && module_list_.pid == context.pid &&
            module_list_.component_id == context.component_id &&
            module_list_.carousel_id == context.carousel_id &&
            module_list_.private_descriptor_bytes == dii.private_descriptor_bytes &&
            download_id_ == dii.download_id &&
            previous->second.info.module_version == info.module_version &&
            previous->second.info.module_size == 0 &&
            previous->second.info.descriptor_bytes == info.descriptor_bytes &&
            previous->second.block_size == dii.block_size &&
            previous->second.data_event_id == dii.data_event_id &&
            previous->second.carousel_id == context.carousel_id &&
            previous->second.component_id == context.component_id;
        state.preserve_pending = can_preserve;
        replacement.emplace(info.module_id, std::move(state));
        continue;
      }
      const auto blocks =
          (static_cast<std::size_t>(info.module_size) + dii.block_size - 1u) / dii.block_size;
      if (blocks > limits_.max_blocks_per_module)
        return capacity_failure(CarouselDiagnosticReason::inflight_block_limit, 0, blocks,
                                limits_.max_blocks_per_module);
      state.expected_block_count = static_cast<std::uint32_t>(blocks);
      const auto previous = modules_.find(info.module_id);
      const bool can_preserve =
          !effective_gap && previous != modules_.end() && download_id_ == dii.download_id &&
          module_list_.pid == context.pid && module_list_.component_id == context.component_id &&
          module_list_.carousel_id == context.carousel_id &&
          module_list_.private_descriptor_bytes == dii.private_descriptor_bytes &&
          previous->second.info.module_version == info.module_version &&
          previous->second.info.module_size == info.module_size &&
          previous->second.info.descriptor_bytes == info.descriptor_bytes &&
          previous->second.block_size == dii.block_size &&
          previous->second.data_event_id == dii.data_event_id &&
          previous->second.carousel_id == context.carousel_id &&
          previous->second.component_id == context.component_id;
      if (can_preserve) {
        state.preserve_pending = true;
        preserved_conflict = preserved_conflict || previous->second.conflict;
      }
      replacement.emplace(info.module_id, std::move(state));
    }
    staged_lease->commit_metadata(staged_roster_metadata);
    for (const auto &[id, state] : modules_) {
      (void)state;
      if (!replacement.contains(id))
        change.changed_modules.push_back(id);
    }
    for (const auto &[id, state] : replacement)
      if (!state.preserve_pending)
        change.changed_modules.push_back(id);
    for (auto &[id, state] : replacement) {
      if (!state.preserve_pending)
        continue;
      const auto previous = modules_.find(id);
      if (previous != modules_.end() && download_id_ == dii.download_id &&
          module_list_.pid == context.pid && module_list_.component_id == context.component_id &&
          module_list_.carousel_id == context.carousel_id &&
          module_list_.private_descriptor_bytes == dii.private_descriptor_bytes &&
          previous->second.info.module_version == state.info.module_version &&
          previous->second.info.module_size == state.info.module_size &&
          previous->second.info.descriptor_bytes == state.info.descriptor_bytes &&
          previous->second.block_size == state.block_size &&
          previous->second.data_event_id == state.data_event_id &&
          previous->second.carousel_id == state.carousel_id &&
          previous->second.component_id == state.component_id) {
        state = std::move(previous->second);
        state.transaction_id = dii.transaction_id;
        if (dii_content_changed && !state.published && !state.conflict &&
            state.completion_capacity_failed && state.blocks.size() == state.expected_block_count)
          state.retry_after_dii_change = true;
      }
      state.preserve_pending = false;
    }
    for (auto &[id, state] : replacement) {
      (void)id;
      if (!state.generation) {
        if (!api::allocate_monotonic(next_module_generation, state.generation))
          throw api::Error{KIRINO_LIMIT};
      }
    }
    std::size_t next_received_bytes = 0;
    std::size_t next_received_blocks = 0;
    for (const auto &[id, module] : replacement) {
      (void)id;
      next_received_bytes = saturated_add(next_received_bytes, module.bytes);
      next_received_blocks = saturated_add(next_received_blocks, module.blocks.size());
    }
    modules_ = std::move(replacement);
    download_id_ = dii.download_id;
    received_bytes_ = next_received_bytes;
    received_block_count_ = next_received_blocks;
    inflight_block_metadata_bytes_ = next_received_blocks * received_block_node_metadata_cost();
    roster_lease_ = std::move(staged_lease);
    retained_bytes_ = completed_count_ = 0;
    for (const auto &[id, module] : modules_) {
      (void)id;
      if (module.completed) {
        ++completed_count_;
        retained_bytes_ += module.completed->wire.capacity();
      }
    }
    gap_ = unknown_size_count != 0 || preserved_conflict;
    next_module_list.gap = gap_;
    if (dii_content_changed) {
      ++content_revision_;
      ++progress_revision_;
    }
    if (dii_content_changed && roster_revision_ != std::numeric_limits<std::uint64_t>::max())
      ++roster_revision_;
    next_module_list.content_revision = roster_revision_;
    next_module_list.revision = revision_;
    module_list_ = std::move(next_module_list);
    last_diagnostic_reason_ = effective_gap             ? CarouselDiagnosticReason::continuity_gap
                              : unknown_size_count != 0 ? CarouselDiagnosticReason::unknown_size
                              : preserved_conflict      ? CarouselDiagnosticReason::block_conflict
                                                        : CarouselDiagnosticReason::accepted;
    last_capacity_.reset();
    return gap_ ? CarouselStatus::incomplete : CarouselStatus::accepted;
  }
  if (message.kind != CarouselMessageKind::ddb || !message.ddb) {
    last_diagnostic_reason_ = CarouselDiagnosticReason::unsupported;
    return CarouselStatus::unsupported;
  }
  const auto &ddb = *message.ddb;
  const auto data = ddb.bytes();
  if (!download_id_ || *download_id_ != ddb.download_id) {
    last_diagnostic_reason_ = CarouselDiagnosticReason::unknown_download;
    return CarouselStatus::stale;
  }
  auto it = modules_.find(ddb.module_id);
  if (it == modules_.end()) {
    last_diagnostic_reason_ = CarouselDiagnosticReason::unknown_module;
    return CarouselStatus::stale;
  }
  auto &module = it->second;
  if (module.size_unknown) {
    gap_ = true;
    module_list_.gap = true;
    return record_status(module, CarouselStatus::incomplete,
                         CarouselDiagnosticReason::unknown_size);
  }
  if ((context.data_event_id && *context.data_event_id != 0x0f &&
       *context.data_event_id != module.data_event_id) ||
      (context.component_id && module.component_id &&
       *context.component_id != *module.component_id) ||
      (context.carousel_id && module.carousel_id && *context.carousel_id != *module.carousel_id))
    return record_status(module, CarouselStatus::conflict,
                         CarouselDiagnosticReason::data_event_id_mismatch);
  if (ddb.module_version != module.info.module_version)
    return record_status(module, CarouselStatus::stale,
                         CarouselDiagnosticReason::module_version_mismatch);
  if (ddb.block_number >= module.expected_block_count)
    return record_status(module, CarouselStatus::malformed,
                         CarouselDiagnosticReason::invalid_block_number);
  const auto expected_last_section =
      static_cast<std::uint8_t>(std::min<std::uint32_t>(module.expected_block_count - 1u, 0xffu));
  if (ddb.last_section_number != expected_last_section)
    return record_status(module, CarouselStatus::conflict,
                         CarouselDiagnosticReason::block_sequence_mismatch);
  const auto expected = ddb.block_number + 1u == module.expected_block_count
                            ? static_cast<std::size_t>(module.info.module_size) -
                                  static_cast<std::size_t>(ddb.block_number) * module.block_size
                            : static_cast<std::size_t>(module.block_size);
  const auto slot = module.blocks.find(ddb.block_number);
  bool retry_completed_module = false;
  if (slot != module.blocks.end()) {
    if (std::equal(slot->second.bytes.begin(), slot->second.bytes.end(), data.begin(),
                   data.end())) {
      const bool all_blocks_received = module.blocks.size() == module.expected_block_count;
      if (!module.published && all_blocks_received &&
          (module.retry_after_dii_change ||
           (module.completion_capacity_failed &&
            module.last_reason == CarouselDiagnosticReason::retained_byte_limit &&
            completion_cost(module) <= budget_->max_bytes() - budget_->retained_bytes()))) {
        module.retry_after_dii_change = false;
        retry_completed_module = true;
      } else {
        // A duplicate must retain the pending failure until a bounded retry can
        // succeed.
        if (!module.published && all_blocks_received &&
            module.last_reason != CarouselDiagnosticReason::none &&
            module.last_reason != CarouselDiagnosticReason::incomplete) {
          last_diagnostic_reason_ = module.last_reason;
          last_capacity_ = module.last_capacity;
        } else
          return record_status(module, CarouselStatus::duplicate,
                               CarouselDiagnosticReason::duplicate);
        return CarouselStatus::duplicate;
      }
    } else {
      module.conflict = true;
      module.published = false;
      module.completion_capacity_failed = false;
      module.retry_after_dii_change = false;
      module.last_status = CarouselStatus::conflict;
      module.last_reason = CarouselDiagnosticReason::block_conflict;
      gap_ = true;
      module_list_.gap = true;
      if (module.completed) {
        retained_bytes_ -= module.completed->wire.capacity();
        module.completed.reset();
        --completed_count_;
        ++content_revision_;
      }
      ++progress_revision_;
      module.last_capacity.reset();
      last_diagnostic_reason_ = CarouselDiagnosticReason::block_conflict;
      return CarouselStatus::conflict;
    }
  }
  if (module.published)
    return record_status(module, CarouselStatus::duplicate, CarouselDiagnosticReason::duplicate);
  if (!retry_completed_module) {
    if (data.size() != expected)
      return record_status(module, CarouselStatus::malformed,
                           CarouselDiagnosticReason::invalid_block_length);
    const auto projected_module_bytes = saturated_add(module.bytes, data.size());
    if (projected_module_bytes > limits_.max_module_bytes) {
      gap_ = true;
      module_list_.gap = true;
      return record_status(
          module, CarouselStatus::capacity_exceeded, CarouselDiagnosticReason::module_size_limit,
          capacity_evidence(module.bytes, projected_module_bytes, limits_.max_module_bytes));
    }
    if (received_block_count_ >= limits_.max_inflight_blocks) {
      gap_ = true;
      module_list_.gap = true;
      return record_status(
          module, CarouselStatus::capacity_exceeded, CarouselDiagnosticReason::inflight_block_limit,
          capacity_evidence(received_block_count_, saturated_add(received_block_count_, 1u),
                            limits_.max_inflight_blocks));
    }
    const auto projected_inflight_bytes = saturated_add(received_bytes_, data.size());
    if (projected_inflight_bytes > limits_.max_inflight_bytes) {
      gap_ = true;
      module_list_.gap = true;
      return record_status(
          module, CarouselStatus::capacity_exceeded, CarouselDiagnosticReason::inflight_byte_limit,
          capacity_evidence(received_bytes_, projected_inflight_bytes, limits_.max_inflight_bytes));
    }
    const auto node_metadata = received_block_node_metadata_cost();
    auto current_working = saturated_add(received_bytes_, inflight_block_metadata_bytes_);
    current_working = saturated_add(current_working, retained_bytes_);
    const auto projected_working =
        saturated_add(current_working, saturated_add(data.size() * 2u, node_metadata));
    if (projected_working > limits_.max_working_bytes) {
      gap_ = true;
      module_list_.gap = true;
      return record_status(
          module, CarouselStatus::capacity_exceeded, CarouselDiagnosticReason::working_byte_limit,
          capacity_evidence(current_working, projected_working, limits_.max_working_bytes));
    }
    auto block_lease = budget_->reserve(data.size() + node_metadata, nullptr, false,
                                        LeaseKind::storage, LeaseCategory::wire);
    Block block{std::vector<std::byte>(data.begin(), data.end()), std::move(block_lease)};
    kirino::analysis::count_work(kirino::analysis::Work::assembly_copy_bytes, data.size());
    const auto inserted = module.blocks.emplace(ddb.block_number, std::move(block)).second;
    if (!inserted)
      return record_status(module, CarouselStatus::duplicate, CarouselDiagnosticReason::duplicate);
    module.bytes += data.size();
    received_bytes_ += data.size();
    ++received_block_count_;
    inflight_block_metadata_bytes_ += node_metadata;
    ++progress_revision_;
  }
  if (module.blocks.size() == module.expected_block_count)
    module.completion_source_offset = context.completion_source_offset;
  return complete_module(module, context, stamp);
}

CarouselStatus Carousel::record_status(ModuleState &module, CarouselStatus value,
                                       CarouselDiagnosticReason reason,
                                       std::optional<CarouselCapacityEvidence> evidence) {
  last_diagnostic_reason_ = reason;
  if (value == CarouselStatus::duplicate || value == CarouselStatus::stale ||
      value == CarouselStatus::malformed || value == CarouselStatus::conflict)
    return value;
  if (module.last_status != value || module.last_reason != reason)
    ++progress_revision_;
  module.last_status = value;
  module.last_reason = reason;
  if (value == CarouselStatus::capacity_exceeded) {
    module.last_capacity = evidence;
    last_capacity_ = evidence;
    if (retryable_completion_capacity_reason(reason))
      module.completion_capacity_failed = true;
  } else {
    module.last_capacity.reset();
  }
  last_diagnostic_reason_ = reason;
  return value;
}

CarouselStatus Carousel::complete_module(ModuleState &module, const ComponentContext &context,
                                         const KirinoBroadcastStamp &stamp) {
  if (module.blocks.size() != module.expected_block_count) {
    return record_status(module, CarouselStatus::incomplete, CarouselDiagnosticReason::incomplete);
  }
  module.completion_capacity_failed = false;
  if (module.conflict)
    return record_status(module, CarouselStatus::conflict,
                         CarouselDiagnosticReason::block_conflict);
  if (module.bytes != module.info.module_size) {
    gap_ = true;
    module_list_.gap = true;
    return record_status(module, CarouselStatus::malformed,
                         CarouselDiagnosticReason::invalid_block_length);
  }

  const auto required = completion_cost(module);
  std::unique_ptr<BroadcastLease> lease;
  try {
    lease = budget_->reserve(required, nullptr, false, LeaseKind::storage, LeaseCategory::wire);
  } catch (const api::Error &e) {
    if (e.status != KIRINO_LIMIT)
      throw;
    return record_status(module, CarouselStatus::capacity_exceeded,
                         CarouselDiagnosticReason::retained_byte_limit,
                         capacity_evidence(budget_->retained_bytes(),
                                           saturated_add(budget_->retained_bytes(), required),
                                           budget_->max_bytes()));
  }
  auto result = std::make_shared<CompletedModule>();
  result->info = module.info;
  kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copies);
  kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes,
                               module_info_copy_bytes(module.info));
  if (module.original_size)
    result->compression = ModuleCompression{module.compression, *module.original_size};
  result->context = context;
  result->context.source_offset = module.source_offset;
  result->completion_source_offset = module.completion_source_offset;
  result->stamp = stamp;
  result->key = *module_key(module.info.module_id);
  result->wire.reserve(module.bytes);
  for (const auto &[number, block] : module.blocks) {
    (void)number;
    kirino::analysis::count_work(kirino::analysis::Work::assembly_copy_bytes, block.bytes.size());
    result->wire.insert(result->wire.end(), block.bytes.begin(), block.bytes.end());
  }
  if (result->wire.size() != module.info.module_size)
    return record_status(module, CarouselStatus::malformed,
                         CarouselDiagnosticReason::invalid_block_length);
  result->lease = std::move(lease);
  module.completed = std::move(result);
  ++completed_count_;
  module.published = true;
  retained_bytes_ += module.completed->wire.capacity();
  ++content_revision_;
  return record_status(module, CarouselStatus::complete, CarouselDiagnosticReason::accepted);
}

ChangeSet Carousel::retry_completion(uint16_t id, const KirinoBroadcastStamp &stamp) {
  ChangeSet change;
  change.module_id = id;
  auto found = modules_.find(id);
  if (found == modules_.end() || !scope_) {
    change.status = CarouselStatus::stale;
    return change;
  }
  auto &module = found->second;
  if (!module.completed && module.completion_capacity_failed &&
      module.blocks.size() == module.expected_block_count) {
    auto content = content_revision_, progress = progress_revision_;
    change.status = complete_module(module, *scope_, stamp);
    change.content_changed = content != content_revision_;
    change.progress_changed = progress != progress_revision_;
  }
  change.completed = module.completed;
  return change;
}

std::shared_ptr<const CompletedModule> Carousel::completed(uint16_t id) const {
  auto found = modules_.find(id);
  return found == modules_.end() ? nullptr : found->second.completed;
}

OwnedModuleProgress Carousel::progress(uint16_t id, size_t max_missing) const {
  OwnedModuleProgress owned;
  auto found = modules_.find(id);
  if (found == modules_.end())
    return owned;
  const auto &module = found->second;
  auto remaining_indices = std::min({max_missing, limits_.max_progress_missing_block_indices,
                                     size_t(module.expected_block_count - module.blocks.size())});
  owned.lease =
      budget_->reserve(sizeof(OwnedModuleProgress) + remaining_indices * sizeof(uint16_t));
  auto &progress = owned.value;
  progress.missing_block_indices.reserve(remaining_indices);
  progress.module_id = id;
  progress.module_version = module.info.module_version;
  progress.size_known = !module.size_unknown;
  progress.declared_size = module.info.module_size;
  progress.expected_block_count = module.expected_block_count;
  progress.received_block_count = static_cast<std::uint32_t>(
      std::min<std::size_t>(module.blocks.size(), std::numeric_limits<std::uint32_t>::max()));
  progress.missing_block_count = progress.expected_block_count - progress.received_block_count;
  progress.received_byte_count = static_cast<std::uint32_t>(
      std::min<std::size_t>(module.bytes, std::numeric_limits<std::uint32_t>::max()));
  progress.complete = module.published;
  progress.conflicted = module.conflict;
  progress.last_status = module.last_status;
  progress.last_reason = module.last_reason;
  progress.last_capacity = module.last_capacity;
  const auto append_missing = [&](std::uint32_t index) {
    if (remaining_indices == 0 || index > std::numeric_limits<std::uint16_t>::max())
      return false;
    progress.missing_block_indices.push_back(static_cast<std::uint16_t>(index));
    --remaining_indices;
    return true;
  };
  std::uint32_t next_index = 0;
  for (const auto &[received_index, bytes] : module.blocks) {
    (void)bytes;
    while (next_index < received_index && remaining_indices != 0) {
      if (!append_missing(next_index))
        break;
      ++next_index;
    }
    if (remaining_indices == 0)
      break;
    next_index = received_index + 1u;
  }
  while (next_index < module.expected_block_count && remaining_indices != 0) {
    if (!append_missing(next_index))
      break;
    ++next_index;
  }
  progress.missing_block_indices_count =
      static_cast<std::uint32_t>(progress.missing_block_indices.size());
  progress.missing_block_indices_complete =
      progress.missing_block_indices.size() == progress.missing_block_count;
  return owned;
}
} // namespace kirino::broadcast
