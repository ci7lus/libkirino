// SPDX-License-Identifier: MPL-2.0
#include "catalog.hpp"
#include "api/status_boundary.hpp"
#include "association.hpp"
#include <algorithm>
#include <aribtlv/types.hpp>
#include <set>
#include <string_view>

namespace kirino::mmt {
namespace {
using api::Error;

auto bytes(const auto &value) { return std::string_view(value.data(), value.size()); }

size_t invalid_utf8(std::string_view value) {
  size_t invalid = value.starts_with("\xef\xbb\xbf") ? 1 : 0;
  for (size_t i = 0; i < value.size();) {
    const auto first = uint8_t(value[i]);
    if (first < 0x80) {
      ++i;
      continue;
    }
    const size_t length = first >= 0xc2 && first <= 0xdf   ? 2
                          : first >= 0xe0 && first <= 0xef ? 3
                          : first >= 0xf0 && first <= 0xf4 ? 4
                                                           : 0;
    bool valid = length && length <= value.size() - i;
    for (size_t n = 1; valid && n < length; ++n)
      valid = (uint8_t(value[i + n]) & 0xc0) == 0x80;
    if (valid) {
      const auto second = uint8_t(value[i + 1]);
      valid = !(first == 0xe0 && second < 0xa0) && !(first == 0xed && second >= 0xa0) &&
              !(first == 0xf0 && second < 0x90) && !(first == 0xf4 && second >= 0x90);
    }
    if (valid)
      i += length;
    else {
      ++invalid;
      ++i;
    }
  }
  return invalid;
}

Text text(const auto &value) {
  return {std::string(value.data(), value.size()), invalid_utf8(bytes(value))};
}

bool same(const Text &a, const auto &b) { return bytes(a.bytes) == bytes(b); }

bool same(const Event &a, const aribtlv::EventInfo &b) {
  if (a.id != b.event_id || a.running_status != b.running_status ||
      a.free_ca_mode != b.free_ca_mode || a.start_unix_ms != b.start_time_unix_milliseconds ||
      a.duration_seconds != b.duration_seconds || bytes(a.language) != bytes(b.language) ||
      !same(a.title, b.title) || !same(a.description, b.description) ||
      !same(a.extended_description, b.extended_description) ||
      a.extended_items.size() != b.extended_items.size() || a.genres.size() != b.genres.size())
    return false;
  for (size_t i = 0; i < a.extended_items.size(); ++i)
    if (!same(a.extended_items[i].description, b.extended_items[i].description) ||
        !same(a.extended_items[i].value, b.extended_items[i].value))
      return false;
  for (size_t i = 0; i < a.genres.size(); ++i) {
    const auto &g = b.genres[i];
    if (a.genres[i] != std::array<uint8_t, 4>{g.level1, g.level2, g.user1, g.user2})
      return false;
  }
  return true;
}

bool same(const PFSection &a, const aribtlv::MhEitSection &b) {
  return a.number == b.section_number && a.last == b.last_section_number &&
         a.segment_last == b.segment_last_section_number && a.last_table == b.last_table_id &&
         b.events.size() == size_t(a.event.has_value()) &&
         (!a.event || same(*a.event, b.events.front()));
}

bool same(const ServiceDescription &a, const aribtlv::ServiceDescriptionInfo &b) {
  return a.service_id == b.service_id && a.service_type == b.service_type &&
         a.running_status == b.running_status && a.eit_schedule == b.eit_schedule &&
         a.eit_present_following == b.eit_present_following && a.free_ca_mode == b.free_ca_mode &&
         same(a.provider, b.provider_name) && same(a.name, b.service_name);
}

TableSource source(const auto &value) {
  return {from_provider(value.context), value.source_packet_id, value.tlv_stream_id,
          value.original_network_id, value.table_id};
}

ProgramSubject subject(const aribtlv::MhEitSection &value) {
  return {source(value), value.service_id};
}

void add(size_t &total, size_t n, const Limits &limits) {
  if (total > limits.max_metadata_bytes || n > limits.max_metadata_bytes - total)
    throw Error{KIRINO_LIMIT};
  total += n;
}

bool equal(KirinoAcquisitionItem a, KirinoAcquisitionItem b) {
  return a.state == b.state && a.reasons == b.reasons;
}

const PresentFollowing *published(const std::shared_ptr<const Information> &root,
                                  const ProgramSubject &key) {
  if (root)
    for (const auto &pair : root->programs)
      if (pair->subject == key)
        return pair.get();
  return nullptr;
}

void replace(auto &values, auto value, auto matches) {
  const auto found = std::find_if(values.begin(), values.end(), matches);
  if (found == values.end())
    values.push_back(std::move(value));
  else
    *found = std::move(value);
}
} // namespace

struct Catalog::Workspace::Block {
  std::shared_ptr<const Reservation> reservation;
  void *base;
  size_t size, alignment;
};

void *Catalog::Workspace::do_allocate(size_t bytes, size_t alignment) {
  alignment = std::max(alignment, alignof(Block));
  if (alignment > SIZE_MAX - sizeof(Block))
    throw Error{KIRINO_LIMIT};
  const auto prefix = (sizeof(Block) + alignment - 1) & ~(alignment - 1);
  if (bytes > SIZE_MAX - prefix || prefix + bytes > SIZE_MAX - 256)
    throw Error{KIRINO_LIMIT};
  const auto size = prefix + bytes;
  auto reservation = budget_.reserve(StorageKind::catalog, size + 256);
  auto *base = std::pmr::new_delete_resource()->allocate(size, alignment);
  auto *result = static_cast<std::byte *>(base) + prefix;
  new (result - sizeof(Block)) Block{std::move(reservation), base, size, alignment};
  return result;
}

void Catalog::Workspace::do_deallocate(void *pointer, size_t, size_t) {
  auto *block = reinterpret_cast<Block *>(static_cast<std::byte *>(pointer) - sizeof(Block));
  auto reservation = std::move(block->reservation);
  const auto base = block->base;
  const auto size = block->size, alignment = block->alignment;
  block->~Block();
  std::pmr::new_delete_resource()->deallocate(base, size, alignment);
}

std::shared_ptr<Catalog::Workspace> Catalog::make_workspace(Budget &budget) {
  auto owner = budget.reserve(StorageKind::catalog, sizeof(Workspace) + 256);
  return std::make_shared<Workspace>(budget, std::move(owner));
}

Catalog::Catalog(KirinoObservationID observation, Budget budget)
    : budget_(std::move(budget)), resource_(make_workspace(budget_)), observation_(observation),
      pending_(resource_.get()),
      service_issues_(budget_.limits().max_information_subjects, resource_.get()),
      time_issues_(budget_.limits().max_information_subjects, resource_.get()),
      route_issues_(evidence_limit(), resource_.get()),
      ntp_issues_(evidence_limit(), resource_.get()),
      mpt_issues_(evidence_limit(), resource_.get()) {}

std::shared_ptr<Information> Catalog::updated_root(Change change) {
  const bool typed = change != Change::clock, clock = change != Change::typed;
  const size_t descriptions = current_ ? current_->descriptions.size() : 0;
  const size_t programs = current_ ? current_->programs.size() : 0;
  const size_t times = current_ ? current_->time_tables.size() : 0;
  const size_t rosters = current_ ? current_->rosters.size() : 0;
  const size_t flows = current_ ? current_->flows.size() : 0;
  const size_t ntp = current_ ? current_->ntp.size() : 0;
  const size_t mpts = current_ ? current_->mpt_evidence.size() : 0;
  const size_t receipts = current_ ? current_->scope_receipts.size() : 0;
  const uint64_t revision = current_ ? current_->revision : 0;
  const uint64_t typed_revision = current_ ? current_->typed_revision : 0;
  const uint64_t clock_revision = current_ ? current_->clock_revision : 0;
  if (revision == UINT64_MAX || (typed && typed_revision == UINT64_MAX) ||
      (clock && clock_revision == UINT64_MAX))
    throw Error{KIRINO_LIMIT};
  auto reservation =
      budget_.reserve(StorageKind::catalog,
                      sizeof(Information) + 256 +
                          (descriptions + programs + times + rosters + flows + ntp + mpts + 7) *
                              sizeof(std::shared_ptr<const void>) +
                          (receipts + 1) * sizeof(ScopeReceipt));
  auto next = std::make_shared<Information>();
  next->reservation_ = std::move(reservation);
  next->observation = observation_;
  next->revision = revision + 1;
  next->typed_revision = typed_revision + typed;
  next->clock_revision = clock_revision + clock;
  next->descriptions.reserve(descriptions + 1);
  next->programs.reserve(programs + 1);
  next->time_tables.reserve(times + 1);
  next->rosters.reserve(rosters + 1);
  next->flows.reserve(flows + 1);
  next->ntp.reserve(ntp + 1);
  next->mpt_evidence.reserve(mpts + 1);
  next->scope_receipts.reserve(receipts + 1);
  if (current_) {
    next->inventory = current_->inventory;
    next->rosters.assign(current_->rosters.begin(), current_->rosters.end());
    next->descriptions.assign(current_->descriptions.begin(), current_->descriptions.end());
    next->programs.assign(current_->programs.begin(), current_->programs.end());
    next->time_tables.assign(current_->time_tables.begin(), current_->time_tables.end());
    next->flows.assign(current_->flows.begin(), current_->flows.end());
    next->ntp.assign(current_->ntp.begin(), current_->ntp.end());
    next->mpt_evidence.assign(current_->mpt_evidence.begin(), current_->mpt_evidence.end());
    next->scope_receipts.assign(current_->scope_receipts.begin(), current_->scope_receipts.end());
  }
  return next;
}

void Catalog::apply_scope(Information &root, ProgramSubject key, uint8_t version, uint8_t mask,
                          uint64_t offset) {
  const auto generation = route_generation(&root, key.source.context);
  if (!generation || (key.source.table_id != 0x8b && key.source.table_id != 0x9f))
    return;
  const auto found = std::find_if(root.scope_receipts.begin(), root.scope_receipts.end(),
                                  [&](const auto &receipt) { return receipt.subject == key; });
  if (found != root.scope_receipts.end()) {
    if (found->version == version && found->route_generation == generation)
      mask |= found->section_mask;
    *found = {key, version, mask, generation, offset};
  } else {
    if (root.scope_receipts.size() >= root.programs.size() + root.descriptions.size())
      throw Error{KIRINO_LIMIT};
    root.scope_receipts.push_back({key, version, mask, generation, offset});
  }
}

void Catalog::remember_scope(ProgramSubject key, uint8_t version, uint8_t mask, uint64_t offset) {
  const auto generation = route_generation(current_.get(), key.source.context);
  if (!generation || (key.source.table_id != 0x8b && key.source.table_id != 0x9f))
    return;
  for (const auto &receipt : current_->scope_receipts)
    if (receipt.subject == key && receipt.version == version &&
        receipt.route_generation == generation && (receipt.section_mask & mask) == mask)
      return;
  auto next = updated_root();
  apply_scope(*next, key, version, mask, offset);
  commit(std::move(next));
}

std::shared_ptr<Information> Catalog::prepare_membership() { return updated_root(); }

void Catalog::stage_inventory(Information &next, std::shared_ptr<const Inventory> inventory) {
  if (current_ && current_->inventory) {
    const auto &old = *current_->inventory;
    const bool equal =
        old.tracks == inventory->tracks && old.services.size() == inventory->services.size() &&
        std::equal(old.services.begin(), old.services.end(), inventory->services.begin(),
                   [](const auto &a, const auto &b) {
                     return a.transport == b.transport && a.id.source.value == b.id.source.value &&
                            a.id.value == b.id.value && a.mpt_acquired == b.mpt_acquired &&
                            a.mpt_source_packet == b.mpt_source_packet &&
                            a.unsupported_assets == b.unsupported_assets &&
                            a.mpt_route_generation == b.mpt_route_generation;
                   });
    if (equal)
      inventory = current_->inventory;
  }
  next.inventory = std::move(inventory);
  std::erase_if(next.mpt_evidence, [&](const auto &evidence) {
    return std::none_of(next.inventory->services.begin(), next.inventory->services.end(),
                        [&](const auto &service) {
                          return service.id.value == evidence->id.value &&
                                 (!service.mpt_source_packet ||
                                  service.mpt_source_packet == evidence->source_packet_id);
                        });
  });
}

void Catalog::commit(std::shared_ptr<const Information> next) noexcept {
  current_ = std::move(next);
  if (sink_ && current_)
    sink_->published(*current_);
}

void Catalog::commit_membership(std::shared_ptr<const Information> next) noexcept {
  if (current_ && current_->inventory && next->inventory)
    for (const auto &service : current_->inventory->services)
      if (std::none_of(next->inventory->services.begin(), next->inventory->services.end(),
                       [&](const auto &entry) { return entry.id.value == service.id.value; }))
        mpt_issues_.published(service.id.value);
  commit(std::move(next));
  refresh_state();
}

std::shared_ptr<const PFSection> Catalog::copy_section(const aribtlv::MhEitSection &value) {
  const auto &limits = budget_.limits();
  size_t cost = sizeof(PFSection) + 256;
  for (const auto &event : value.events) {
    add(cost,
        event.language.size() + event.title.size() + event.description.size() +
            event.extended_description.size() + 4 * 128,
        limits);
    add(cost, event.extended_items.size() * (sizeof(ExtendedItem) + 256), limits);
    for (const auto &item : event.extended_items)
      add(cost, item.description.size() + item.value.size(), limits);
    add(cost, event.genres.size() * sizeof(std::array<uint8_t, 4>), limits);
  }
  auto reservation = budget_.reserve(StorageKind::catalog, cost);
  auto next = std::shared_ptr<PFSection>(new PFSection);
  next->reservation_ = std::move(reservation);
  next->number = value.section_number;
  next->last = value.last_section_number;
  next->segment_last = value.segment_last_section_number;
  next->last_table = value.last_table_id;
  next->observed_offset = value.input_offset;
  for (const auto &event : value.events) {
    Event converted;
    converted.id = event.event_id;
    converted.running_status = event.running_status;
    converted.free_ca_mode = event.free_ca_mode;
    converted.start_unix_ms = event.start_time_unix_milliseconds;
    converted.duration_seconds = event.duration_seconds;
    converted.language.assign(event.language.data(), event.language.size());
    converted.title = text(event.title);
    converted.description = text(event.description);
    converted.extended_description = text(event.extended_description);
    converted.extended_items.reserve(event.extended_items.size());
    converted.genres.reserve(event.genres.size());
    for (const auto &item : event.extended_items)
      converted.extended_items.push_back({text(item.description), text(item.value)});
    for (const auto &genre : event.genres)
      converted.genres.push_back({genre.level1, genre.level2, genre.user1, genre.user2});
    next->event.emplace(std::move(converted));
  }
  return next;
}

Catalog::LogicalUsage Catalog::other_information(const ProgramSubject &key) const {
  LogicalUsage total;
  for (const auto &[other, pending] : pending_) {
    if (other == key)
      continue;
    const auto old = published(current_, other);
    total.events += std::max(pending.active ? pending.events() : 0, old ? old->event_count() : 0);
    total.sections += std::max(pending.active ? pending.sections() : 0, old ? size_t(2) : 0);
  }
  if (current_)
    for (const auto &table : current_->programs) {
      const auto pending = pending_.find(table->subject);
      if (table->subject != key && pending == pending_.end()) {
        total.events += table->event_count();
        total.sections += 2;
      }
    }
  return total;
}

void Catalog::accept_section(const aribtlv::MhEitSection &value) {
  // ARIB TR-B39 2.5-E1, 14.3.1: process 0/1 even when later sections are declared.
  if (!value.current_next || value.table_id != 0x8b || value.section_number > 1)
    return;
  const auto key = subject(value);
  const auto &limits = budget_.limits();
  auto found = pending_.find(key);
  if (found == pending_.end()) {
    if (pending_.size() >= limits.max_information_subjects)
      throw Error{KIRINO_LIMIT};
    found = pending_.try_emplace(key).first;
  }
  auto &pending = found->second;
  const auto generation = route_generation(current_.get(), key.source.context);
  if (pending.active && pending.route_generation != generation) {
    pending.slots = {};
    pending.repeat_mask = 0;
    pending.active = pending.conflict = pending.limited = pending.unsupported = false;
  }
  if (value.events.size() > 1) {
    pending.slots = {};
    pending.version = value.version;
    pending.last = value.last_section_number;
    pending.active = pending.conflict = pending.limited = false;
    pending.unsupported = true;
    if (unsupported_sections_ != UINT64_MAX)
      ++unsupported_sections_;
    return;
  }
  const auto old = published(current_, key);
  if (old && old->version == value.version) {
    const auto &previous = value.section_number == 0 ? old->present : old->following;
    if (!same(*previous, value)) {
      pending.slots = {};
      pending.version = value.version;
      pending.last = value.last_section_number;
      pending.active = pending.conflict = true;
      pending.unsupported = false;
      return;
    }
    if (pending.version == value.version && !pending.unsupported)
      pending.limited = false;
    pending.repeat_mask |= uint8_t(1u << value.section_number);
    if (pending.repeat_mask == 3) {
      pending.repeat_mask = 0;
      remember_scope(key, value.version, 3, value.input_offset);
      if (sink_ && current_)
        sink_->program_received(*current_, {key, value.version, 3, generation, value.input_offset});
    } else
      remember_scope(key, value.version, uint8_t(1u << value.section_number), value.input_offset);
    return;
  }
  if ((pending.conflict || pending.unsupported) && pending.version == value.version)
    return;
  if (!pending.active || pending.version != value.version) {
    pending.slots = {};
    pending.repeat_mask = 0;
    pending.version = value.version;
    pending.last = value.last_section_number;
    pending.route_generation = generation;
    pending.active = true;
    pending.conflict = pending.unsupported = false;
  }
  if (pending.last != value.last_section_number) {
    pending.conflict = true;
    return;
  }
  auto &slot = pending.slots[value.section_number];
  if (slot) {
    if (!same(*slot, value))
      pending.conflict = true;
    return;
  }
  const auto other = other_information(key);
  if (other.sections >= limits.max_information_sections ||
      pending.sections() >= limits.max_information_sections - other.sections ||
      other.events > limits.max_information_events ||
      pending.events() > limits.max_information_events - other.events ||
      value.events.size() > limits.max_information_events - other.events - pending.events())
    throw Error{KIRINO_LIMIT};
  slot = copy_section(value);
  if (!pending.slots[0] || !pending.slots[1])
    return;
  const auto &present = *pending.slots[0];
  const auto &following = *pending.slots[1];
  if (present.last_table != following.last_table ||
      (present.event && following.event && present.event->id == following.event->id)) {
    pending.conflict = true;
    return;
  }
  auto reservation = budget_.reserve(StorageKind::catalog, sizeof(PresentFollowing) + 256);
  auto pair = std::shared_ptr<PresentFollowing>(new PresentFollowing);
  pair->reservation_ = std::move(reservation);
  pair->subject = key;
  pair->version = pending.version;
  pair->present = pending.slots[0];
  pair->following = pending.slots[1];
  auto next = updated_root();
  replace(next->programs, std::shared_ptr<const PresentFollowing>(pair),
          [&](const auto &item) { return item->subject == key; });
  apply_scope(*next, key, value.version, 3, value.input_offset);
  commit(std::move(next));
  pending.slots = {};
  pending.active = pending.limited = false;
}

void Catalog::accept_services(const aribtlv::MhSdtSnapshot &value) {
  if (!value.current_next)
    return;
  const auto key = source(value);
  if (current_)
    for (const auto &old : current_->descriptions)
      if (old->source == key && old->version == value.version) {
        if (old->services.size() == value.services.size() &&
            std::equal(old->services.begin(), old->services.end(), value.services.begin(),
                       [](const auto &a, const auto &b) { return same(a, b); })) {
          service_issues_.repeat(key, value.version);
          remember_scope({key, 0}, value.version, 1, value.input_offset);
        } else
          service_issues_.record(key, value.version, KIRINO_ACQUISITION_REASON_CONFLICT);
        return;
      }
  if (const auto issue = service_issues_.find(key);
      issue && issue->version == value.version &&
      (issue->reasons & KIRINO_ACQUISITION_REASON_CONFLICT))
    return;
  const auto &limits = budget_.limits();
  const auto count = current_ ? current_->descriptions.size() : 0;
  const bool existing =
      current_ && std::any_of(current_->descriptions.begin(), current_->descriptions.end(),
                              [&](const auto &old) { return old->source == key; });
  if ((!existing && count >= limits.max_information_subjects) || value.services.size() > 256)
    throw Error{KIRINO_LIMIT};
  std::pmr::set<uint16_t> services(resource_.get());
  for (const auto &service : value.services)
    if (!services.insert(service.service_id).second) {
      service_issues_.record(key, value.version, KIRINO_ACQUISITION_REASON_CONFLICT);
      return;
    }
  size_t cost = sizeof(ServiceTable) + 256;
  add(cost, value.services.size() * sizeof(ServiceDescription), limits);
  for (const auto &service : value.services)
    add(cost, service.provider_name.size() + service.service_name.size() + 256, limits);
  auto reservation = budget_.reserve(StorageKind::catalog, cost);
  auto table = std::make_shared<ServiceTable>();
  table->reservation_ = std::move(reservation);
  table->source = key;
  table->version = value.version;
  table->observed_offset = value.input_offset;
  table->services.reserve(value.services.size());
  for (const auto &service : value.services)
    table->services.push_back({service.service_id, service.service_type, service.running_status,
                               service.eit_schedule, service.eit_present_following,
                               service.free_ca_mode, text(service.provider_name),
                               text(service.service_name)});
  auto next = updated_root();
  replace(next->descriptions, std::shared_ptr<const ServiceTable>(table),
          [&](const auto &old) { return old->source == key; });
  apply_scope(*next, {key, 0}, value.version, 1, value.input_offset);
  commit(std::move(next));
  service_issues_.published(key);
}

void Catalog::accept_time(const aribtlv::MhTotInfo &value) {
  const auto key = std::pair(from_provider(value.context), value.source_packet_id);
  if (current_)
    for (const auto &old : current_->time_tables)
      if (old->context == from_provider(value.context) &&
          old->packet_id == value.source_packet_id &&
          old->unix_ms == value.time_unix_milliseconds) {
        time_issues_.repeat(key, value.time_unix_milliseconds);
        return;
      }
  const auto count = current_ ? current_->time_tables.size() : 0;
  const bool existing =
      current_ &&
      std::any_of(current_->time_tables.begin(), current_->time_tables.end(), [&](const auto &old) {
        return old->context == from_provider(value.context) &&
               old->packet_id == value.source_packet_id;
      });
  if (!existing && count >= budget_.limits().max_information_subjects)
    throw Error{KIRINO_LIMIT};
  auto reservation = budget_.reserve(StorageKind::catalog, sizeof(TimeTable) + 256);
  auto table = std::make_shared<TimeTable>();
  table->reservation_ = std::move(reservation);
  table->context = from_provider(value.context);
  table->packet_id = value.source_packet_id;
  table->unix_ms = value.time_unix_milliseconds;
  table->observed_offset = value.input_offset;
  auto next = updated_root(Change::clock);
  replace(next->time_tables, std::shared_ptr<const TimeTable>(table), [&](const auto &old) {
    return old->context == from_provider(value.context) && old->packet_id == value.source_packet_id;
  });
  commit(std::move(next));
  time_issues_.published(key);
}

KirinoStatus Catalog::accept(const aribtlv::MhEitSection &value) {
  const auto result = api::boundary([&] {
    accept_section(value);
    return KIRINO_OK;
  });
  if (result == KIRINO_LIMIT) {
    const auto failed = pending_.find(subject(value));
    if (failed == pending_.end())
      events_limited_ = true;
    else
      failed->second.limited = true;
    for (auto &[key, pending] : pending_) {
      (void)key;
      pending.limited |= pending.active;
      pending.slots = {};
      pending.active = false;
    }
  }
  refresh_state();
  return result;
}

KirinoStatus Catalog::accept(const aribtlv::MhSdtSnapshot &value) {
  const auto result = api::boundary([&] {
    accept_services(value);
    return KIRINO_OK;
  });
  if (result == KIRINO_LIMIT)
    service_issues_.record(source(value), value.version, KIRINO_ACQUISITION_REASON_LIMIT);
  refresh_state();
  return result;
}

KirinoStatus Catalog::accept(const aribtlv::MhTotInfo &value) {
  const auto result = api::boundary([&] {
    accept_time(value);
    return KIRINO_OK;
  });
  if (result == KIRINO_LIMIT)
    time_issues_.record({from_provider(value.context), value.source_packet_id},
                        value.time_unix_milliseconds, KIRINO_ACQUISITION_REASON_LIMIT);
  refresh_state();
  return result;
}

KirinoAcquisitionItem Catalog::program_state(const ProgramSubject &key) const {
  const bool available = published(current_, key) != nullptr;
  KirinoAcquisitionItem result{
      available ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_UNOBSERVED, 0};
  const auto found = pending_.find(key);
  if (found == pending_.end())
    return result;
  const auto &pending = found->second;
  if (pending.active || pending.conflict || pending.limited)
    result.state = available ? KIRINO_ACQUISITION_STALE : KIRINO_ACQUISITION_PARTIAL;
  if (pending.unsupported)
    result.state = KIRINO_ACQUISITION_UNSUPPORTED;
  if (pending.conflict)
    result.reasons |= KIRINO_ACQUISITION_REASON_CONFLICT;
  else if (pending.active)
    result.reasons |= KIRINO_ACQUISITION_REASON_INCOMPLETE;
  if (pending.limited)
    result.reasons |= KIRINO_ACQUISITION_REASON_LIMIT;
  return result;
}

KirinoAcquisitionItem Catalog::service_state(const TableSource &key) const {
  const bool available =
      current_ && std::any_of(current_->descriptions.begin(), current_->descriptions.end(),
                              [&](const auto &table) { return table->source == key; });
  KirinoAcquisitionItem result{
      available ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_UNOBSERVED, 0};
  if (const auto issue = service_issues_.find(key)) {
    result.state = available ? KIRINO_ACQUISITION_STALE : KIRINO_ACQUISITION_PARTIAL;
    result.reasons = issue->reasons;
  }
  return result;
}

void Catalog::refresh_state() {
  InformationState next;
  next.inventory.state = current_ && current_->inventory ? KIRINO_ACQUISITION_AVAILABLE
                                                         : KIRINO_ACQUISITION_UNOBSERVED;
  next.services.state = current_ && !current_->descriptions.empty() ? KIRINO_ACQUISITION_AVAILABLE
                                                                    : KIRINO_ACQUISITION_UNOBSERVED;
  next.events.state = current_ && !current_->programs.empty() ? KIRINO_ACQUISITION_AVAILABLE
                                                              : KIRINO_ACQUISITION_UNOBSERVED;
  next.clock.state = current_ && !current_->time_tables.empty() ? KIRINO_ACQUISITION_AVAILABLE
                                                                : KIRINO_ACQUISITION_UNOBSERVED;
  next.route_evidence.state = current_ && !current_->flows.empty() ? KIRINO_ACQUISITION_AVAILABLE
                                                                   : KIRINO_ACQUISITION_UNOBSERVED;
  next.ntp_evidence.state = current_ && !current_->ntp.empty() ? KIRINO_ACQUISITION_AVAILABLE
                                                               : KIRINO_ACQUISITION_UNOBSERVED;
  next.mpt_evidence.state = current_ && !current_->mpt_evidence.empty()
                                ? KIRINO_ACQUISITION_AVAILABLE
                                : KIRINO_ACQUISITION_UNOBSERVED;
  bool unsupported = false;
  for (const auto &[key, pending] : pending_) {
    (void)pending;
    const auto state = program_state(key);
    unsupported |= state.state == KIRINO_ACQUISITION_UNSUPPORTED;
    next.events.reasons |= state.reasons;
  }
  if (unsupported)
    next.events.state = KIRINO_ACQUISITION_UNSUPPORTED;
  else if (next.events.reasons)
    next.events.state = current_ && !current_->programs.empty() ? KIRINO_ACQUISITION_STALE
                                                                : KIRINO_ACQUISITION_PARTIAL;
  const auto issues = [](KirinoAcquisitionItem &item, uint32_t reasons) {
    if (!reasons)
      return;
    if (item.state != KIRINO_ACQUISITION_UNSUPPORTED)
      item.state = item.state == KIRINO_ACQUISITION_AVAILABLE ? KIRINO_ACQUISITION_STALE
                                                              : KIRINO_ACQUISITION_PARTIAL;
    item.reasons |= reasons;
  };
  issues(next.services, service_issues_.reasons());
  issues(next.events, events_limited_ ? KIRINO_ACQUISITION_REASON_LIMIT : 0);
  issues(next.clock, time_issues_.reasons());
  issues(next.route_evidence, route_issues_.reasons());
  issues(next.ntp_evidence, ntp_issues_.reasons());
  issues(next.mpt_evidence, mpt_issues_.reasons());
  next.unsupported_program_sections = unsupported_sections_;
  next.revision = state_.revision;
  if (!equal(next.inventory, state_.inventory) || !equal(next.services, state_.services) ||
      !equal(next.events, state_.events) || !equal(next.clock, state_.clock) ||
      !equal(next.route_evidence, state_.route_evidence) ||
      !equal(next.ntp_evidence, state_.ntp_evidence) ||
      !equal(next.mpt_evidence, state_.mpt_evidence)) {
    if (next.revision != UINT64_MAX)
      ++next.revision;
  }
  state_ = next;
}

void Catalog::reset(KirinoObservationID observation) {
  pending_.clear();
  current_.reset();
  state_ = {};
  observation_ = observation;
  service_issues_.reset();
  time_issues_.reset();
  events_limited_ = false;
  unsupported_sections_ = 0;
  route_issues_.reset();
  ntp_issues_.reset();
  mpt_issues_.reset();
}
} // namespace kirino::mmt
