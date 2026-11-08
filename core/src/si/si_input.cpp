// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "catalog/catalog_internal.hpp"
#include "catalog/service_selection.hpp"
#include "input/input_internal.hpp"
#include "si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <array>
using namespace kirino::analysis;

TSState::TSState(KirinoAnalysisConfig c, TSState *borrowed, std::shared_ptr<Budget> shared)
    : config(c), selection(kirino::selection::parse(c.selection)), assembler({188, 4096, 405, 16}) {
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
  if (!config.max_retained_bytes)
    config.max_retained_bytes = 16 * 1024 * 1024;
  budget = shared
               ? std::move(shared)
               : std::make_shared<Budget>(config, borrowed ? borrowed->budget->retained : nullptr);
  for (auto pid : {0, 0x11, 0x12, 0x14, 0x27})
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
    auto status = kirino::create_source_identity(budget->retained, &created);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    owner.reset(created);
  }
  if (const auto *sid = std::get_if<kirino::selection::TSSid>(&selection))
    selected_sid = sid->value;
  else if (const auto *canonical = std::get_if<kirino::selection::Canonical>(&selection)) {
    if (canonical->value.source.value != owner->id.value)
      throw kirino::api::Error{KIRINO_SOURCE_CHANGED};
    const auto key = owner->catalog->ts_service_key(canonical->value);
    if (!key)
      throw kirino::api::Error{KIRINO_UNSUPPORTED};
    selected_sid = key->sid;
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
  recording_origin.initialize(summary.observation, {KIRINO_TRANSPORT_TS, {.ts = {0, selected_sid}}},
                              budget,
                              {config.assume_origin_continuity, config.assumed_elapsed_limit});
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
  summary.selection = {
      {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE}, {}, summary.observation};
}

TSState::~TSState() {
  if (broadcast)
    (void)set_broadcast(nullptr, nullptr);
  if (owns_roster)
    identity->catalog->detach(roster_owner);
  kirino_source_identity_release(identity);
}

bool TSState::accepts_ts_subject(uint16_t tsid, uint16_t sid) const {
  return accepts_service(identity->catalog->service(roster_owner, {tsid, sid}));
}

size_t TSState::retained_bytes() const {
  return budget->usage().wire + framer.buffered_bytes() + assembler.retained_bytes() -
         broadcast_retained;
}

size_t TSState::section_count() const { return catalog_sections; }

void TSState::enforce_limits() const {
  if (retained_bytes() > config.max_bytes || section_count() > config.max_sections)
    throw Limit{};
}

void TSState::feed_framing(std::span<const uint8_t> bytes, uint64_t offset, bool eof) {
  struct Sink final : kirino::transport::PacketSink {
    TSState &analysis;

    explicit Sink(TSState &a) : analysis(a) {}

    void packet(std::span<const uint8_t> bytes, uint64_t offset, size_t) override {
      analysis.observe(bytes, offset);
    }

    void gap(uint64_t) override {
      kirino::timing::clock_attempt(analysis, [](auto &clock) { clock.discontinuity(); });
      analysis.assembler.reset();
      analysis.broadcast_retained = 0;
      if (analysis.broadcast)
        analysis.broadcast->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
      analysis.partial_kinds.clear();
      analysis.refresh_state();
    }
  } sink(*this);

  framer.feed(bytes, offset, eof, sink);
}

void TSState::pump(bool eof) { feed_framing({}, next_offset, eof); }

void TSState::observe(std::span<const uint8_t> packet, uint64_t offset) {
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
        reclaim(0);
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
        if (stage)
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
    else if ((pid == 0x12 && (id == 0x4e || id == 0x4f)) ||
             (pid == 0x27 && id == 0x4e &&
              (fragment.size() < 7 || std::to_integer<uint8_t>(fragment[6]) < 2)))
      kind = 3;
    else if (pid == 0x14 && (id == 0x70 || id == 0x73))
      kind = 4;
    if (kind && (*kind == 1 || *kind == 3) && collection_service() && fragment.size() >= 5) {
      auto sid = uint16_t((std::to_integer<uint16_t>(fragment[3]) << 8) |
                          std::to_integer<uint16_t>(fragment[4]));
      if (sid != collection_service())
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

void TSState::begin_epoch(uint64_t offset, KirinoObservationID *out) {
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

void TSState::reset_epoch(uint64_t offset, KirinoObservationID next) {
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
  framer.clear();
  catalog_sections = 0;
  content_cache.reset();
  program_cache.reset();
  typed_roster_cache.reset();
  raw_roster_cache.reset();
  ++collection_revision;
  ++media_content_revision;
  ++roster_revision;
  summary = {};
  published_services_state = published_events_state = {};
  summary.observation = next;
  summary.typed_content_revision = collection_revision;
  if (config.observe_clock && !programs_only && !clocks)
    summary.clock_mapping = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
  kirino::timing::clock_attempt(*this, [&](auto &clock) { clock.reset(offset); });
  next_offset = offset;
  has_offset = true;
  input_bytes = invalid_sections = sequence = clock_offset = clock_sequence = 0;
  discarded_input_bytes = evicted_sections = 0;
  limited_kinds = stale_kinds = 0;
  broadcast_time = {};
  finished = false;
  terminal = KIRINO_OK;
  refresh_state();
}

void TSState::reclaim(unsigned stage) {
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
                  ((key.id == 2 || key.id == 0x4e || key.id == 0x4f) && collection_service() &&
                   key.extension != collection_service());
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
    if (!pf_table(t).published.empty()) {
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

void TSState::discard_input(size_t remaining) {
  // SI backpressure never blocks transport delivery. Drop the unfinished
  // observation interval and reacquire from the next sync boundary.
  kirino::timing::clock_attempt(*this, [](auto &clock) { clock.pressure(); });
  discarded_input_bytes +=
      std::min(uint64_t(remaining + framer.buffered_bytes()), UINT64_MAX - discarded_input_bytes);
  input_bytes += std::min(uint64_t(remaining), UINT64_MAX - input_bytes);
  next_offset += remaining;
  framer.clear();
  assembler.reset();
  broadcast_retained = 0;
  if (broadcast)
    broadcast->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  partial_kinds.clear();
  limited_kinds |= 31;
  refresh_state();
}

void TSState::update_broadcast_subscriptions() {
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
        std::set<uint16_t> pids;
        for (const auto &[number, section] : table.published) {
          (void)number;
          const auto &pmt = std::get<ProgramMapSection>(section.data->parsed);
          for (const auto &component : pmt.components) {
            if (!pids.insert(component.elementary_pid).second || !component.component_id ||
                !component.bxml_info || !component.bxml_info->carousel_info)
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
            // Other data components, such as captions, are PES rather than
            // sections. Assembling them would report false continuity gaps.
            if (c.stream_type == 0x0d)
              desired.insert(c.pid);
      }
    }
  }
  auto si_owned = [&](uint16_t pid) {
    return pid == 0 || pid == 0x11 || pid == 0x12 || pid == 0x14 || pid == 0x27 ||
           pmt_pids.contains(pid);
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

KirinoAnalysis::KirinoAnalysis(KirinoAnalysisConfig config, std::shared_ptr<Budget> budget) {
  const auto intent = kirino::selection::parse(config.selection);
  if (const auto *canonical = std::get_if<kirino::selection::Canonical>(&intent)) {
    if (!config.identity || config.identity->id.value != canonical->value.source.value)
      throw kirino::api::Error{KIRINO_SOURCE_CHANGED};
    const auto transport = config.identity->catalog->service_transport(canonical->value);
    if (transport == KIRINO_TRANSPORT_UNKNOWN)
      throw kirino::api::Error{KIRINO_UNSUPPORTED};
    if (config.transport == KIRINO_TRANSPORT_UNKNOWN)
      config.transport = transport;
    else if (config.transport != transport)
      throw kirino::api::Error{KIRINO_UNSUPPORTED};
  }
  switch (config.transport) {
  case KIRINO_TRANSPORT_UNKNOWN:
  case KIRINO_TRANSPORT_TS:
    state = std::make_unique<kirino::analysis::TSState>(config, nullptr, std::move(budget));
    break;
  case KIRINO_TRANSPORT_MMT:
    state = std::make_unique<kirino::analysis::MMTState>(config, std::move(budget));
    break;
  default:
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  }
}

KirinoAnalysis::~KirinoAnalysis() = default;

kirino::analysis::TSState *KirinoAnalysis::ts() noexcept {
  const auto *p = std::get_if<std::unique_ptr<kirino::analysis::TSState>>(&state);
  return p ? p->get() : nullptr;
}

const kirino::analysis::TSState *KirinoAnalysis::ts() const noexcept {
  const auto *p = std::get_if<std::unique_ptr<kirino::analysis::TSState>>(&state);
  return p ? p->get() : nullptr;
}

kirino::analysis::MMTState *KirinoAnalysis::mmt() noexcept {
  const auto *p = std::get_if<std::unique_ptr<kirino::analysis::MMTState>>(&state);
  return p ? p->get() : nullptr;
}

const kirino::analysis::MMTState *KirinoAnalysis::mmt() const noexcept {
  const auto *p = std::get_if<std::unique_ptr<kirino::analysis::MMTState>>(&state);
  return p ? p->get() : nullptr;
}

std::shared_ptr<Budget> KirinoAnalysis::budget() const {
  return ts() ? ts()->budget : mmt()->budget();
}
