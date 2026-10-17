// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"
#include <algorithm>
using namespace kirino::analysis;

namespace {
uint16_t u16(const Bytes &b, size_t p) { return uint16_t((uint16_t(b[p]) << 8) | b[p + 1]); }

bool newer(uint8_t a, uint8_t b) {
  auto distance = (a - b) & 31;
  return distance > 0 && distance < 16;
}

size_t wire_size(const std::map<uint8_t, Section> &sections) {
  size_t size = 0;
  for (const auto &[n, s] : sections) {
    (void)n;
    size += s.raw.size();
  }
  return size;
}
} // namespace

void KirinoAnalysis::accept(const kirino::broadcast::TSSectionObservation &observed) {
  using namespace kirino;
  const auto input = std::span<const std::byte>(observed.bytes);
  if (input.size() < 3)
    return;
  const auto id = std::to_integer<uint8_t>(input[0]);
  if (!((observed.pid == 0 && id == 0) || (pmt_pids.contains(observed.pid) && id == 2) ||
        (observed.pid == 0x11 && (id == 0x42 || id == 0x46)) ||
        (observed.pid == 0x12 && (id == 0x4e || id == 0x4f)) ||
        (observed.pid == 0x14 && (id == 0x70 || id == 0x73))))
    return;
  Bytes raw(reinterpret_cast<const uint8_t *>(input.data()),
            reinterpret_cast<const uint8_t *>(input.data()) + input.size());
  TableKey key;
  key.pid = observed.pid;
  key.id = id;
  bool time = id == 0x70 || id == 0x73;
  if (!time && raw.size() < 8) {
    ++invalid_sections;
    return;
  }
  if (!time) {
    key.extension = u16(raw, 3);
    if ((id == 2 || id == 0x4e || id == 0x4f) && config.service_id &&
        key.extension != config.service_id)
      return;
  }
  if ((id == 0x4e || id == 0x4f) && raw.size() >= 14) {
    key.tsid = u16(raw, 8);
    key.onid = u16(raw, 10);
  }
  if ((id == 0x42 || id == 0x46) && raw.size() >= 11) {
    key.tsid = key.extension;
    key.onid = u16(raw, 8);
  }
  if (!tables.contains(key) && tables.size() >= config.max_sections)
    throw Limit{};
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
  }
  if (id == 2) {
    broadcast::ProgramMapSection parsed;
    valid =
        broadcast::parse_program_map_section(input, parsed) == broadcast::TSSectionStatus::accepted;
  }
  if (id == 0x42 || id == 0x46) {
    auto parsed = si::parse_sdt(input, caps);
    if (parsed.status == si::ParseStatus::capacity_exceeded)
      throw Limit{};
    if (parsed.status == si::ParseStatus::out_of_memory)
      throw std::bad_alloc{};
    valid = parsed.valid();
  }
  if (id == 0x4e || id == 0x4f) {
    auto parsed = si::parse_eit(input, caps);
    if (parsed.status == si::ParseStatus::capacity_exceeded)
      throw Limit{};
    if (parsed.status == si::ParseStatus::out_of_memory)
      throw std::bad_alloc{};
    valid = parsed.valid();
    if (valid)
      events = parsed.snapshot->events.size();
  }
  if (time) {
    si::TotSnapshot parsed;
    valid = (id == 0x73 ? si::parse_tot(input, parsed) : si::parse_tdt(input, parsed)) ==
            si::ParseStatus::ok;
  }
  if (!valid) {
    ++invalid_sections;
    tables[key].invalid = true;
    return;
  }
  if (!time && !(raw[5] & 1))
    return;
  auto &t = tables[key];
  t.invalid = t.conflict;
  uint8_t version = time ? 0 : uint8_t((raw[5] >> 1) & 31), number = time ? 0 : raw[6],
          last = time ? 0 : raw[7];
  if (number > last) {
    ++invalid_sections;
    t.invalid = true;
    return;
  }
  if (time) {
    auto old = wire_size(t.published);
    if (raw.size() > config.max_bytes || retained_bytes() - old > config.max_bytes - raw.size())
      throw Limit{};
    if (t.published.empty() && section_count() >= config.max_sections)
      throw Limit{};
    t.published.clear();
    t.published.emplace(0, Section{std::move(raw), observed.source_offset, 0});
    return;
  }
  if (!t.published.empty() && version == t.published_version) {
    auto found = t.published.find(number);
    if (found == t.published.end() || found->second.raw != raw) {
      t.invalid = true;
      t.conflict = true;
      ++invalid_sections;
    }
    return;
  }
  if (!t.published.empty() && !newer(version, t.published_version))
    return;
  if (!t.pending.empty() && version != t.pending_version) {
    if (!newer(version, t.pending_version))
      return;
    t.pending.clear();
    t.conflict = false;
  }
  if (t.pending.empty()) {
    t.pending_version = version;
    t.last = last;
    t.conflict = false;
    t.invalid = false;
  }
  if (t.last != last) {
    t.invalid = true;
    t.conflict = true;
    ++invalid_sections;
    return;
  }
  if (auto found = t.pending.find(number); found != t.pending.end()) {
    if (found->second.raw != raw) {
      t.invalid = true;
      t.conflict = true;
      ++invalid_sections;
    }
    return;
  }
  if (section_count() >= config.max_sections || raw.size() > config.max_bytes ||
      retained_bytes() > config.max_bytes - raw.size())
    throw Limit{};
  t.pending.emplace(number, Section{std::move(raw), observed.source_offset, events});
  if (t.pending.size() != size_t(t.last) + 1 || t.conflict)
    return;
  size_t total_events = 0;
  for (const auto &[other_key, other] : tables)
    for (const auto &[n, s] : other_key == key ? t.pending : other.published) {
      (void)n;
      if (s.events > config.max_events - total_events)
        throw Limit{};
      total_events += s.events;
    }
  if (id == 0) {
    broadcast::ProgramAssociationCatalog catalog(256, 256);
    broadcast::TSSectionStatus status = broadcast::TSSectionStatus::incomplete;
    for (const auto &[n, s] : t.pending) {
      (void)n;
      status = catalog.ingest(bytes(s.raw));
    }
    if (status == broadcast::TSSectionStatus::capacity_exceeded)
      throw Limit{};
    if (!catalog.snapshot()) {
      t.invalid = true;
      t.conflict = true;
      ++invalid_sections;
      return;
    }
    std::set<uint16_t> selected;
    for (auto [sid, pid] : catalog.snapshot()->programs)
      if (!config.service_id || config.service_id == sid)
        selected.insert(pid);
    if (selected.size() > 256)
      throw Limit{};
    for (auto pid : pmt_pids)
      if (!selected.contains(pid))
        assembler.unsubscribe(pid);
    for (auto pid : selected)
      if (!pmt_pids.contains(pid) &&
          assembler.subscribe(pid) != broadcast::TSSectionStatus::accepted)
        throw Limit{};
    pmt_pids = std::move(selected);
    current_pat = key;
  }
  if (id == 2) {
    broadcast::ProgramMapCatalog catalog;
    broadcast::ProgramMapIdentity identity{std::nullopt, std::nullopt, key.extension, key.pid};
    broadcast::TSSectionStatus status = broadcast::TSSectionStatus::incomplete;
    for (const auto &[n, s] : t.pending) {
      (void)n;
      status = catalog.ingest(identity, bytes(s.raw));
    }
    if (status == broadcast::TSSectionStatus::capacity_exceeded)
      throw Limit{};
    if (!catalog.snapshot()) {
      t.invalid = true;
      t.conflict = true;
      ++invalid_sections;
      return;
    }
  }
  t.published = std::move(t.pending);
  t.pending.clear();
  t.published_version = version;
}
