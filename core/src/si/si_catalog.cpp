// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "detail/section_crc.hpp"
#include "input/input_internal.hpp"
#include "si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
using namespace kirino::analysis;

namespace {
uint8_t u8(std::byte b) { return std::to_integer<uint8_t>(b); }

uint16_t u16(std::span<const std::byte> b, size_t p) {
  return uint16_t((uint16_t(u8(b[p])) << 8) | u8(b[p + 1]));
}

bool equal(const Section &s, std::span<const std::byte> wire) {
  return std::equal(wire.begin(), wire.end(), s.raw().begin(), s.raw().end());
}

void update_identity_roster(auto &&update) {
  try {
    update();
  } catch (const kirino::api::Error &error) {
    if (error.status == KIRINO_LIMIT)
      throw Limit{};
    throw;
  }
}

std::optional<IdentityProofs> freeze_identities(const kirino::analysis::TSState &a,
                                                const TableKey &key, const Table &table,
                                                uint64_t offset) {
  if (!a.program_authority || (key.id != 0 && key.id != 2))
    return std::nullopt;
  // Same wire after removal/readdition has a new incarnation. Match its epoch
  // and accepted offset before copying values into optional-owned storage.
  IdentityProofs proof;
  for (auto p = a.program_authority->program_history.rbegin();
       p != a.program_authority->program_history.rend(); ++p) {
    if (p->offset != offset || p->observation.source.value != a.summary.observation.source.value ||
        p->observation.acquisition_epoch != a.summary.observation.acquisition_epoch)
      continue;
    bool matches = true;
    for (const auto &[number, section] : table.pending) {
      (void)number;
      matches &= std::any_of(p->content->owners.begin(), p->content->owners.end(),
                             [&](const auto &owner) { return owner->raw == section.raw(); });
    }
    if (!matches)
      continue;
    if (key.id == 0) {
      for (const auto &service : p->content->services)
        if (service.transport.value.ts.transport_stream_id == key.extension)
          proof.services.emplace_back(service.transport.value.ts.service_id, service.id);
      break;
    }
    auto service = std::find_if(
        p->content->services.begin(), p->content->services.end(), [&](const auto &service) {
          return service.transport.value.ts.service_id == key.extension &&
                 service.details.ts.pmt_pid == key.pid &&
                 (!a.current_pat ||
                  service.transport.value.ts.transport_stream_id == a.current_pat->extension);
        });
    if (service == p->content->services.end())
      continue;
    proof.service = service->id;
    for (size_t i = 0; i < service->component_count; ++i) {
      const auto &track = service->components[i];
      proof.tracks.push_back({track.transport.value.ts.pid, track.transport.value.ts.stream_type,
                              track.id, track.observed_offset});
    }
    break;
  }
  const size_t bytes = sizeof(IdentityProofs) + 64 +
                       proof.services.capacity() * sizeof(proof.services[0]) +
                       proof.tracks.capacity() * sizeof(TrackIdentityProof);
  proof.reservation = std::make_unique<Reservation>(a.budget, Usage{0, bytes, bytes, 0});
  return proof;
}
} // namespace

void TSState::accept(const kirino::broadcast::TSSectionObservation &observed) {
  using namespace kirino;
  const auto input = std::span<const std::byte>(observed.bytes);
  if (input.size() < 3)
    return;
  const auto id = u8(input[0]);
  if (programs_only && id != 0 && id != 2 && id != 0x42)
    return;
  if (!((observed.pid == 0 && id == 0) || (pmt_pids.contains(observed.pid) && id == 2) ||
        (observed.pid == 0x11 && (id == 0x42 || id == 0x46)) ||
        (observed.pid == 0x12 && (id == 0x4e || id == 0x4f)) ||
        (observed.pid == 0x27 && id == 0x4e) ||
        (observed.pid == 0x14 && (id == 0x70 || id == 0x73))))
    return;
  bool time = id == 0x70 || id == 0x73;
  if (input.size() < (time ? 8u : 12u)) {
    ++invalid_sections;
    return;
  }
  TableKey key{observed.pid, 0, 0, 0, id};
  if (!time) {
    key.extension = u16(input, 3);
    if ((id == 2 || id == 0x4e || id == 0x4f) && collection_service() &&
        key.extension != collection_service())
      return;
  }
  if ((id == 0x4e || id == 0x4f) && input.size() >= 14) {
    key.tsid = u16(input, 8);
    key.onid = u16(input, 10);
  }
  if ((id == 0x42 || id == 0x46) && input.size() >= 11) {
    key.tsid = key.extension;
    key.onid = u16(input, 8);
  }
  if (!tables.contains(key) && tables.size() >= config.max_sections)
    throw Limit{};
  auto &t = tables[key];
  if (observed.pid == 0x27 && !t.pf) {
    t.pf_reservation = std::make_unique<Reservation>(
        budget, Usage{0, sizeof(TableState) + 8 * (sizeof(Section) + 64),
                      sizeof(TableState) + 8 * (sizeof(Section) + 64), 0});
    t.pf = std::make_unique<TableState>();
  }
  auto invalid = [&](bool conflict = false) {
    ++invalid_sections;
    bool change = !t.invalid || (conflict && !t.conflict);
    t.invalid = true;
    t.conflict |= conflict;
    if (t.pf && input.size() >= 8 && u8(input[6]) < 2) {
      change |= !t.pf->invalid || (conflict && !t.pf->conflict);
      t.pf->invalid = true;
      t.pf->conflict |= conflict;
    }
    if (change)
      changed(false);
  };
  // Before reuse, independently validate declared extent, syntax and CRC.
  auto declared = size_t(((u8(input[1]) & 15) << 8) | u8(input[2])) + 3;
  if (declared != input.size() || (id == 0x70 ? input.size() != 8 || (u8(input[1]) & 0x80u) != 0
                                              : !broadcast::section_crc_valid(input))) {
    invalid();
    return;
  }
  if (!time && !(u8(input[5]) & 1))
    return;
  auto version = time ? uint8_t(0) : uint8_t((u8(input[5]) >> 1) & 31);
  auto number = time ? uint8_t(0) : u8(input[6]);
  auto last = time ? uint8_t(0) : u8(input[7]);
  if (number > last || (observed.pid == 0x27 && (last < 1 || last > 3))) {
    invalid();
    return;
  }
  if (t.pf && number < 2 && t.pf->invalid && !t.pf->conflict) {
    auto &pair = *t.pf;
    const auto &parts =
        !pair.pending.empty() && pair.pending_version == version ? pair.pending : pair.published;
    const auto part_version =
        &parts == &pair.pending ? pair.pending_version : pair.published_version;
    if (auto found = parts.find(number);
        part_version == version && found != parts.end() && equal(found->second, input)) {
      pair.invalid = false;
      changed(false);
    }
  }
  bool recovered = t.invalid && !t.conflict;
  bool same_version_conflict = false;
  if (!time && !t.published.empty() && version == t.published_version) {
    auto found = t.published.find(number);
    if (found == t.published.end() || !equal(found->second, input))
      same_version_conflict = true;
    else {
      if (recovered) {
        t.invalid = false;
        changed(false);
      }
      if ((id == 0 || id == 2) && program_table_receipt)
        program_table_receipt(key, t, number, observed.source_offset,
                              observed.completion_source_offset);
      if (id == 0x4e)
        kirino::timing::clock_attempt(
            *this, [&](auto &clock) { clock.reobserve_pf(key, observed.source_offset, number); });
      return;
    }
  }
  if (!time && !same_version_conflict && !t.pending.empty() && version != t.pending_version) {
    t.pending.clear();
    t.conflict = false;
    changed(false);
  }
  if (!time && !same_version_conflict && !t.pending.empty()) {
    if (t.last != last)
      same_version_conflict = true;
    if (auto found = t.pending.find(number); found != t.pending.end()) {
      if (!equal(found->second, input))
        same_version_conflict = true;
      else if (!same_version_conflict) {
        if (recovered) {
          t.invalid = false;
          changed(false);
        }
        if (id == 0x4e && number < 2)
          kirino::timing::clock_attempt(
              *this, [&](auto &clock) { clock.reobserve_pf(key, observed.source_offset, number); });
        return;
      }
    }
  }
  if (time && !t.published.empty() && equal(t.published.begin()->second, input)) {
    const auto &parsed = std::get<si::TotSnapshot>(t.published.begin()->second.data->parsed);
    if (!broadcast_time.valid || broadcast_time.value != parsed.unix_time_seconds) {
      broadcast_time = {parsed.unix_time_seconds, 1, 0, true};
      ++summary.content_revision;
    }
    clock_offset = observed.source_offset;
    clock_sequence = sequence;
    kirino::timing::clock_attempt(*this, [&](auto &clock) {
      clock.utc(t.published.begin()->second.data, observed.source_offset, id);
    });
    if (recovered) {
      t.invalid = false;
      changed(false);
    }
    return;
  }
  auto node = std::make_shared<SectionData>();
  si::ParseCaps caps;
  caps.max_events = std::min(config.max_events, size_t(512));
  caps.max_sdt_services = 256;
  caps.max_decoded_arib_bytes = 4096;
  bool valid = false;
  size_t events = 0;
  if (id == 0) {
    broadcast::ProgramAssociationSection parsed;
    valid = broadcast::parse_program_association_section(input, parsed) ==
            broadcast::TSSectionStatus::accepted;
    node->parsed = std::move(parsed);
  } else if (id == 2) {
    broadcast::ProgramMapSection parsed;
    valid =
        broadcast::parse_program_map_section(input, parsed) == broadcast::TSSectionStatus::accepted;
    node->parsed = std::move(parsed);
  } else if (id == 0x42 || id == 0x46) {
    auto parsed = si::parse_sdt(input, caps);
    if (parsed.status == si::ParseStatus::capacity_exceeded)
      throw Limit{};
    if (parsed.status == si::ParseStatus::out_of_memory)
      throw std::bad_alloc{};
    if ((valid = parsed.valid())) {
      node->raw = std::move(parsed.snapshot->raw_section);
      node->parsed = std::move(*parsed.snapshot);
    }
  } else if (id == 0x4e || id == 0x4f) {
    auto parsed = si::parse_eit(input, caps);
    if (parsed.status == si::ParseStatus::capacity_exceeded)
      throw Limit{};
    if (parsed.status == si::ParseStatus::out_of_memory)
      throw std::bad_alloc{};
    if ((valid = parsed.valid())) {
      events = parsed.snapshot->events.size();
      if (observed.pid == 0x27 && number < 2 && events > 1) {
        invalid();
        return;
      }
      if (observed.pid == 0x27 && number > 1)
        events = 0;
      node->raw = std::move(parsed.snapshot->raw_section);
      node->parsed = std::move(*parsed.snapshot);
    }
  } else {
    si::TotSnapshot parsed;
    valid = (id == 0x73 ? si::parse_tot(input, parsed) : si::parse_tdt(input, parsed)) ==
            si::ParseStatus::ok;
    node->parsed = parsed;
  }
  if (!valid) {
    invalid();
    return;
  }
  if (same_version_conflict) {
    invalid(true);
    return;
  }
  if (node->raw.empty())
    node->raw.assign(input.begin(), input.end());
  count_work(Work::raw_copy, input.size());
  // Account before exposing the new immutable node. Existing publication and
  // caller-held snapshots remain valid if this reservation fails.
  node->account(budget);
  if (!time && section_count() >= config.max_sections)
    throw Limit{};
  if (t.pf && number < 2) {
    size_t remaining = config.max_events;
    for (const auto &[other_key, other] : tables)
      if (other_key != key)
        for (const auto &[n, part] : pf_table(other).published) {
          (void)n;
          if (part.events > remaining)
            throw Limit{};
          remaining -= part.events;
        }
    const bool published = accept_pf(
        t, Section{node, observed.source_offset, events, observed.completion_source_offset},
        version, number, remaining);
    changed(published);
    if (published) {
      limited_kinds &= ~(1u << 3);
      stale_kinds &= ~(1u << 3);
      kirino::timing::clock_attempt(
          *this, [&](auto &clock) { clock.remember_pf(key, observed.source_offset); });
    }
  }
  if (time) {
    if (t.published.empty() && section_count() >= config.max_sections)
      throw Limit{};
    t.published.clear();
    t.published.emplace(0, Section{std::move(node), observed.source_offset, 0});
    t.invalid = false;
    broadcast_time = {
        std::get<si::TotSnapshot>(t.published.begin()->second.data->parsed).unix_time_seconds, 1, 0,
        true};
    clock_offset = observed.source_offset;
    clock_sequence = sequence;
    kirino::timing::clock_attempt(*this, [&](auto &clock) {
      clock.utc(t.published.begin()->second.data, observed.source_offset, id);
    });
    limited_kinds &= ~(1u << 4);
    stale_kinds &= ~(1u << 4);
    ++summary.content_revision;
    changed(false);
    return;
  }
  if (t.pending.empty()) {
    t.pending_version = version;
    t.last = last;
    t.conflict = false;
    t.invalid = false;
  }
  t.invalid = t.conflict;
  t.pending.emplace(number, Section{std::move(node), observed.source_offset, events,
                                    observed.completion_source_offset});
  changed(false);
  if (t.pending.size() != size_t(t.last) + 1 || t.conflict)
    return;
  size_t total_events = 0;
  for (const auto &[other_key, other] : tables)
    for (const auto &[n, s] : other_key == key ? t.pending : pf_table(other).published) {
      (void)n;
      if (s.events > config.max_events - total_events)
        throw Limit{};
      total_events += s.events;
    }
  // Reuse the established whole-table validators for cross-section conflicts.
  if (id == 0) {
    broadcast::ProgramAssociationCatalog catalog(256, 256);
    broadcast::TSSectionStatus status = broadcast::TSSectionStatus::incomplete;
    for (const auto &[n, s] : t.pending) {
      (void)n;
      status = catalog.ingest(s.raw());
    }
    if (status == broadcast::TSSectionStatus::capacity_exceeded)
      throw Limit{};
    if (!catalog.snapshot()) {
      invalid(true);
      return;
    }
    std::set<uint16_t> selected;
    for (auto [sid, pid] : catalog.snapshot()->programs)
      if (!collection_service() || collection_service() == sid)
        selected.insert(pid);
    if (selected.size() > 256)
      throw Limit{};
    for (auto pid : pmt_pids)
      if (!selected.contains(pid)) {
        if (!broadcast_subscriptions.contains(pid))
          assembler.unsubscribe(pid);
        partial_kinds.erase(pid);
      }
    for (auto pid : selected)
      if (!pmt_pids.contains(pid)) {
        auto status = assembler.subscribe(pid);
        if (status != broadcast::TSSectionStatus::accepted &&
            status != broadcast::TSSectionStatus::duplicate)
          throw Limit{};
      }
    pmt_pids = std::move(selected);
    broadcast_subscription_generation = UINT64_MAX;
    current_pat = key;
    if (!program_authority)
      update_identity_roster([&] {
        identity->catalog->pat(roster_owner, key.extension, catalog.snapshot()->programs);
      });
  }
  if (id == 2) {
    broadcast::ProgramMapCatalog catalog;
    broadcast::ProgramMapIdentity identity{std::nullopt, std::nullopt, key.extension, key.pid};
    broadcast::TSSectionStatus status = broadcast::TSSectionStatus::incomplete;
    for (const auto &[n, s] : t.pending) {
      (void)n;
      status = catalog.ingest(identity, s.raw());
    }
    if (status == broadcast::TSSectionStatus::capacity_exceeded)
      throw Limit{};
    if (!catalog.snapshot()) {
      invalid(true);
      return;
    }
    if (current_pat && !program_authority)
      update_identity_roster([&] {
        this->identity->catalog->pmt(roster_owner, current_pat->extension, key.extension,
                                     catalog.snapshot()->components, observed.source_offset);
      });
  }
  auto proofs = freeze_identities(*this, key, t, observed.source_offset);
  t.published = std::move(t.pending);
  t.identities.reset();
  if (proofs)
    t.identities.emplace(std::move(*proofs));
  t.pending.clear();
  t.published_version = version;
  if ((id == 0 || id == 2) && program_table_receipt)
    for (const auto &[n, section] : t.published)
      program_table_receipt(key, t, n, section.offset, section.completion_offset);

  if (id == 2)
    broadcast_subscription_generation = UINT64_MAX;
  unsigned kind = id == 0 ? 0 : id == 2 ? 1 : (id == 0x42 || id == 0x46) ? 2 : 3;
  limited_kinds &= ~(1u << kind);
  stale_kinds &= ~(1u << kind);
  if (id == 0 || id == 2 || id == 0x42)
    ++media_content_revision;
  changed(true);
  if (id == 0 || id == 2 || id == 0x42)
    kirino::timing::clock_attempt(*this, [](auto &clock) { clock.configure(); });
  if (id == 0x4e && observed.pid != 0x27)
    kirino::timing::clock_attempt(
        *this, [&](auto &clock) { clock.remember_pf(key, observed.source_offset); });
  if (id == 0 || id == 2 || id == 0x42)
    remember_programs(observed.source_offset, id == 2 ? key.extension : 0);
}
