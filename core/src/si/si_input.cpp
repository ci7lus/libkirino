// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "catalog/catalog_internal.hpp"
#include "input/input_internal.hpp"
#include "si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <array>
using namespace kirino::analysis;

KirinoAnalysis::KirinoAnalysis(KirinoAnalysisConfig c, KirinoAnalysis *borrowed)
    : config(c), assembler({188, 4096, 405, 16}) {
  programs_only = borrowed != nullptr;
  owns_roster = !borrowed;
  if (config.mode != KIRINO_ANALYSIS_FINITE && config.mode != KIRINO_ANALYSIS_CONTINUOUS)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  if (!config.max_bytes)
    config.max_bytes = 1024 * 1024;
  if (!config.max_sections)
    config.max_sections = 256;
  if (!config.max_events)
    config.max_events = 256;
  if (!config.max_input_bytes)
    config.max_input_bytes = 64 * 1024 * 1024;
  if (!config.max_parsed_bytes)
    config.max_parsed_bytes = 4 * 1024 * 1024;
  if (!config.max_snapshots)
    config.max_snapshots = 32;
  if (!config.max_snapshot_bytes)
    config.max_snapshot_bytes = 16 * 1024 * 1024;
  budget = std::make_shared<Budget>(config);
  for (auto pid : {0, 0x11, 0x12, 0x14})
    if ((!programs_only || pid == 0 || pid == 0x11) &&
        (assembler.subscribe(uint16_t(pid)) != kirino::broadcast::TSSectionStatus::accepted))
      throw std::bad_alloc{};
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> owner(
      nullptr, kirino_source_identity_release);
  if (config.identity) {
    kirino_source_identity_retain(config.identity);
    owner.reset(config.identity);
  } else {
    KirinoSourceIdentity *created = nullptr;
    auto status = kirino_source_identity_create(&created);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    owner.reset(created);
  }
  if (borrowed) {
    summary.observation = borrowed->summary.observation;
    roster_owner = borrowed->roster_owner;
  } else {
    auto status = kirino::next_acquisition(*owner, summary.observation);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    roster_owner = summary.observation.acquisition_epoch;
    owner->catalog->attach(roster_owner);
  }
  try {
    if (config.observe_clock && !programs_only) {
      try {
        clocks = std::make_unique<kirino::timing::ClockJournal>(*this);
      } catch (const Limit &) {
        summary.clock_mapping = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
      }
    }
  } catch (...) {
    if (owns_roster)
      owner->catalog->detach(roster_owner);
    throw;
  }
  identity = owner.release();
}

KirinoAnalysis::~KirinoAnalysis() {
  if (broadcast)
    (void)kirino_analysis_set_broadcast(this, nullptr, nullptr);
  if (owns_roster)
    identity->catalog->detach(roster_owner);
  kirino_source_identity_release(identity);
}

size_t KirinoAnalysis::retained_bytes() const {
  return budget->usage().wire + framing.size() + assembler.retained_bytes() - broadcast_retained;
}

size_t KirinoAnalysis::section_count() const { return catalog_sections; }

void KirinoAnalysis::enforce_limits() const {
  if (retained_bytes() > config.max_bytes || section_count() > config.max_sections)
    throw Limit{};
}

void KirinoAnalysis::pump(bool eof) {
  for (;;) {
    if (skip) {
      auto count = std::min(skip, framing.size());
      for (size_t i = 0; i < count; ++i)
        framing.pop_front();
      skip -= count;
      front_offset += count;
      if (skip)
        return;
    }
    if (framing.empty())
      return;
    if (!stride) {
      if (framing.front() != 0x47) {
        framing.pop_front();
        ++front_offset;
        continue;
      }
      for (size_t candidate : {188, 192, 204})
        if (framing.size() > 2 * candidate && framing[candidate] == 0x47 &&
            framing[2 * candidate] == 0x47) {
          stride = candidate;
          break;
        }
      if (!stride && eof && framing.size() >= 188) {
        for (size_t candidate : {188, 192, 204})
          if (framing.size() > candidate && framing[candidate] == 0x47) {
            stride = candidate;
            break;
          }
        if (!stride && framing.size() < 376)
          stride = 188;
      }
      if (!stride) {
        if (framing.size() < 409)
          return;
        framing.pop_front();
        ++front_offset;
        continue;
      }
    }
    if (framing.size() < 188)
      return;
    if (framing.front() != 0x47) {
      stride = 0;
      kirino::timing::clock_attempt(*this, [](auto &clock) { clock.discontinuity(); });
      assembler.reset();
      broadcast_retained = 0;
      if (broadcast)
        broadcast->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
      partial_kinds.clear();
      refresh_state();
      continue;
    }
    std::array<uint8_t, 188> packet;
    for (size_t i = 0; i < 188; ++i) {
      packet[i] = framing.front();
      framing.pop_front();
    }
    auto offset = front_offset;
    front_offset += 188;
    skip = stride - 188;
    observe(packet, offset);
  }
}

void KirinoAnalysis::observe(std::span<const uint8_t> packet, uint64_t offset) {
  if (sequence == UINT64_MAX)
    throw Limit{};
  ++sequence;
  kirino::timing::clock_attempt(*this,
                                [&](auto &clock) { clock.observe(packet, offset, sequence); });
  update_broadcast_subscriptions();
  auto packet_pid = uint16_t(((packet[1] & 31) << 8) | packet[2]);
  auto old_retained =
      broadcast_pids.contains(packet_pid) ? assembler.retained_bytes(packet_pid) : 0;
  auto result = assembler.feed_packet(bytes(packet), offset);
  if (broadcast_pids.contains(packet_pid))
    broadcast_retained = broadcast_retained - old_retained + assembler.retained_bytes(packet_pid);
  using S = kirino::broadcast::TSSectionStatus;
  if (result.status == S::capacity_exceeded) {
    if (broadcast && broadcast_pids.contains(packet_pid)) {
      broadcast->note_gap(KIRINO_ACQUISITION_REASON_LIMIT);
      return;
    }
    throw Limit{};
  }
  if (result.status == S::malformed)
    ++invalid_sections;
  for (const auto &section : result.sections) {
    for (unsigned stage = 0;; ++stage) {
      try {
        accept(section);
        break;
      } catch (const Limit &) {
        if (config.mode == KIRINO_ANALYSIS_FINITE)
          throw;
        if (stage == 3) {
          auto id = std::to_integer<uint8_t>(section.bytes[0]);
          unsigned kind = id == 0                      ? 0
                          : id == 2                    ? 1
                          : (id == 0x42 || id == 0x46) ? 2
                          : (id == 0x4e || id == 0x4f) ? 3
                                                       : 4;
          limited_kinds |= 1u << kind;
          refresh_state();
          break;
        }
        reclaim(stage);
      }
    }
  }
  if (broadcast)
    for (const auto &section : result.sections) {
      std::shared_ptr<const SectionData> receipt;
      if (section.bytes.size() >= 8) {
        auto id = std::to_integer<uint8_t>(section.bytes[0]);
        auto ext = uint16_t((std::to_integer<uint16_t>(section.bytes[3]) << 8) |
                            std::to_integer<uint16_t>(section.bytes[4]));
        auto key = TableKey{section.pid, ext, 0, 0, id};
        if (id == 0x42 && section.bytes.size() >= 11) {
          key.tsid = ext;
          key.onid = uint16_t((std::to_integer<uint16_t>(section.bytes[8]) << 8) |
                              std::to_integer<uint16_t>(section.bytes[9]));
        }
        auto table = tables.find(key);
        if (table != tables.end()) {
          auto number = std::to_integer<uint8_t>(section.bytes[6]);
          for (auto *parts : {&table->second.published, &table->second.pending}) {
            auto found = parts->find(number);
            if (found != parts->end() && found->second.raw() == section.bytes) {
              receipt = found->second.data;
              break;
            }
          }
        }
      }
      KirinoServiceID service{};
      if (section.bytes.size() >= 8 && std::to_integer<uint8_t>(section.bytes[0]) == 2 &&
          current_pat) {
        auto sid = uint16_t((std::to_integer<uint16_t>(section.bytes[3]) << 8) |
                            std::to_integer<uint16_t>(section.bytes[4]));
        service = identity->catalog->service(roster_owner, {current_pat->extension, sid});
      }
      broadcast->enqueue(section, std::move(receipt), service);
    }
  uint16_t pid = uint16_t(((packet[1] & 31) << 8) | packet[2]);
  auto fragment = assembler.partial_section(pid);
  std::optional<unsigned> kind;
  if (!fragment.empty()) {
    auto id = std::to_integer<uint8_t>(fragment[0]);
    if (pid == 0 && id == 0)
      kind = 0;
    else if (pmt_pids.contains(pid) && id == 2)
      kind = 1;
    else if (pid == 0x11 && (id == 0x42 || id == 0x46))
      kind = 2;
    else if (pid == 0x12 && (id == 0x4e || id == 0x4f))
      kind = 3;
    else if (pid == 0x14 && (id == 0x70 || id == 0x73))
      kind = 4;
    if (kind && (*kind == 1 || *kind == 3) && config.service_id && fragment.size() >= 5) {
      auto sid = uint16_t((std::to_integer<uint16_t>(fragment[3]) << 8) |
                          std::to_integer<uint16_t>(fragment[4]));
      if (sid != config.service_id)
        kind.reset();
    }
  }
  auto found = partial_kinds.find(pid);
  if (kind && (found == partial_kinds.end() || found->second != *kind)) {
    partial_kinds[pid] = *kind;
    refresh_state();
  } else if (!kind && found != partial_kinds.end()) {
    partial_kinds.erase(found);
    refresh_state();
  }
}

void KirinoAnalysis::begin_epoch(uint64_t offset, KirinoObservationID *out) {
  KirinoObservationID next{};
  auto status = kirino::next_acquisition(*identity, next);
  if (status != KIRINO_OK)
    throw kirino::api::Error{status};
  reset_epoch(offset, next);
  if (program_authority)
    program_authority->reset_epoch(offset, next);
  if (out)
    *out = next;
}

void KirinoAnalysis::reset_epoch(uint64_t offset, KirinoObservationID next) {
  if (broadcast)
    broadcast->reset(next);
  broadcast_retained = 0;
  for (auto pid : pmt_pids)
    assembler.unsubscribe(pid);
  assembler.reset();
  pmt_pids.clear();
  tables.clear();
  current_pat.reset();
  partial_kinds.clear();
  framing.clear();
  stride = skip = catalog_sections = 0;
  content_cache.reset();
  program_cache.reset();
  typed_roster_cache.reset();
  raw_roster_cache.reset();
  ++collection_revision;
  ++media_content_revision;
  ++roster_revision;
  summary = {};
  summary.observation = next;
  summary.typed_content_revision = collection_revision;
  if (config.observe_clock && !programs_only && !clocks)
    summary.clock_mapping = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
  kirino::timing::clock_attempt(*this, [&](auto &clock) { clock.reset(offset); });
  front_offset = next_offset = offset;
  has_offset = true;
  input_bytes = invalid_sections = sequence = clock_offset = clock_sequence = 0;
  discarded_input_bytes = evicted_sections = 0;
  limited_kinds = stale_kinds = 0;
  broadcast_time = {};
  finished = false;
  terminal = KIRINO_OK;
}

void KirinoAnalysis::reclaim(unsigned stage) {
  bool content = false, any = false;
  for (auto it = tables.begin(); it != tables.end();) {
    auto &[key, t] = *it;
    if (stage == 0) {
      if (!t.pending.empty()) {
        evicted_sections += t.pending.size();
        unsigned kind = key.id == 0                          ? 0
                        : key.id == 2                        ? 1
                        : (key.id == 0x42 || key.id == 0x46) ? 2
                        : (key.id == 0x4e || key.id == 0x4f) ? 3
                                                             : 4;
        limited_kinds |= 1u << kind;
        t.pending.clear();
        any = true;
      }
      ++it;
      continue;
    }
    bool unused = (key.id == 0 && (!current_pat || key != *current_pat)) ||
                  (key.id == 2 && !pmt_pids.contains(key.pid)) ||
                  ((key.id == 2 || key.id == 0x4e || key.id == 0x4f) && config.service_id &&
                   key.extension != config.service_id);
    if (stage == 1 && !unused) {
      ++it;
      continue;
    }
    unsigned kind = key.id == 0                          ? 0
                    : key.id == 2                        ? 1
                    : (key.id == 0x42 || key.id == 0x46) ? 2
                    : (key.id == 0x4e || key.id == 0x4f) ? 3
                                                         : 4;
    limited_kinds |= 1u << kind;
    if (!t.published.empty()) {
      stale_kinds |= 1u << kind;
      content = true;
    }
    evicted_sections += t.published.size() + t.pending.size();
    if (current_pat && key == *current_pat)
      current_pat.reset();
    it = tables.erase(it);
    any = true;
  }
  if (any)
    changed(content);
  else
    refresh_state();
}

void KirinoAnalysis::discard_input(size_t remaining) {
  // SI backpressure never blocks transport delivery. Drop the unfinished
  // observation interval and reacquire from the next sync boundary.
  kirino::timing::clock_attempt(*this, [](auto &clock) { clock.pressure(); });
  discarded_input_bytes +=
      std::min(uint64_t(remaining + framing.size()), UINT64_MAX - discarded_input_bytes);
  input_bytes += std::min(uint64_t(remaining), UINT64_MAX - input_bytes);
  next_offset += remaining;
  front_offset = next_offset;
  framing.clear();
  assembler.reset();
  broadcast_retained = 0;
  if (broadcast)
    broadcast->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  partial_kinds.clear();
  stride = skip = 0;
  limited_kinds |= 31;
  refresh_state();
}

void KirinoAnalysis::update_broadcast_subscriptions() {
  using namespace kirino::broadcast;
  std::set<uint16_t> desired;
  std::shared_ptr<const CatalogContent> content;
  std::shared_ptr<BroadcastBudget> current_budget;
  uint64_t generation = 0;
  if (broadcast) {
    auto root = broadcast->load_publication();
    std::lock_guard lock(broadcast->ingress_mutex);
    generation = broadcast->generation;
    current_budget = broadcast->budget;
    content = root->catalog;
    if (broadcast_subscription_content == content &&
        broadcast_subscription_generation == generation)
      return;
    auto mask = broadcast->request.mask;
    if (mask & (KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS))
      desired.insert(0x24);
    if (mask & KIRINO_BROADCAST_RAW)
      desired.insert(broadcast->request.raw_pids.begin(), broadcast->request.raw_pids.end());
    // The collector publishes asynchronously. Subscribe from the already
    // accepted PMT before the next packet, including within one feed call.
    if (mask & (KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS)) {
      for (const auto &[key, table] : tables) {
        if (key.id != 2 || !pmt_pids.contains(key.pid) || table.invalid || table.conflict)
          continue;
        if (!broadcast->request.services.empty() &&
            !std::binary_search(broadcast->request.services.begin(),
                                broadcast->request.services.end(), key.extension))
          continue;
        for (const auto &[number, section] : table.published) {
          (void)number;
          const auto &pmt = std::get<ProgramMapSection>(section.data->parsed);
          for (const auto &component : pmt.components) {
            if (!component.component_id || !component.bxml_info ||
                !component.bxml_info->carousel_info)
              continue;
            if (!broadcast->request.components.empty() &&
                !std::binary_search(broadcast->request.components.begin(),
                                    broadcast->request.components.end(), *component.component_id))
              continue;
            if (desired.size() >=
                broadcast->limits.max_components + broadcast->limits.max_services + 65) {
              broadcast->gap_locked(KIRINO_ACQUISITION_REASON_LIMIT);
              break;
            }
            desired.insert(component.elementary_pid);
          }
        }
      }
    }
    if (mask && content) {
      desired.insert(content->pmt_pids.begin(), content->pmt_pids.end());
      for (auto &[id, service] : content->service_index) {
        (void)id;
        desired.insert(service->view.pmt_pid);
        if (mask & (KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS))
          for (auto &c : service->components)
            desired.insert(c.pid);
      }
    }
  }
  auto si_owned = [&](uint16_t pid) {
    return pid == 0 || pid == 0x11 || pid == 0x12 || pid == 0x14 || pmt_pids.contains(pid);
  };
  for (auto it = broadcast_pids.begin(); it != broadcast_pids.end();) {
    if (broadcast_subscription_budget != current_budget || !desired.contains(it->first) ||
        si_owned(it->first)) {
      broadcast_retained -= assembler.retained_bytes(it->first);
      if (!si_owned(it->first))
        assembler.unsubscribe(it->first);
      it = broadcast_pids.erase(it);
    } else
      ++it;
  }
  bool subscribed_all = true;
  if (broadcast)
    for (auto pid : desired) {
      if (si_owned(pid) || broadcast_pids.contains(pid))
        continue;
      try {
        auto lease = broadcast->budget->reserve(assembler.maximum_pid_storage());
        auto status = assembler.subscribe(pid);
        if (status != TSSectionStatus::accepted && status != TSSectionStatus::duplicate)
          throw kirino::api::Error{KIRINO_LIMIT};
        broadcast_pids.emplace(pid, std::move(lease));
        broadcast_retained += assembler.retained_bytes(pid);
      } catch (const kirino::api::Error &error) {
        if (error.status != KIRINO_LIMIT)
          throw;
        assembler.unsubscribe(pid);
        std::lock_guard lock(broadcast->ingress_mutex);
        broadcast->gap_locked(KIRINO_ACQUISITION_REASON_LIMIT);
        ++broadcast->diagnostics.ingress_dropped;
        subscribed_all = false;
      }
    }
  broadcast_subscription_budget = std::move(current_budget);
  broadcast_subscription_content = std::move(content);
  broadcast_subscription_generation = subscribed_all ? generation : UINT64_MAX;
  broadcast_subscriptions = std::move(desired);
}
