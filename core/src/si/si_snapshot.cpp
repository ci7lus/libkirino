// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"
#include <algorithm>
#include <chrono>
#include <memory>
#include <tuple>
using namespace kirino::analysis;

namespace {
KirinoSIState state(const Table &t) {
  return t.invalid              ? KIRINO_SI_INVALID
         : !t.pending.empty()   ? KIRINO_SI_PARTIAL
         : !t.published.empty() ? KIRINO_SI_COMPLETE
                                : KIRINO_SI_MISSING;
}

void combine(KirinoSIState &result, KirinoSIState s) {
  if (s == KIRINO_SI_INVALID || result == KIRINO_SI_INVALID)
    result = KIRINO_SI_INVALID;
  else if (s == KIRINO_SI_PARTIAL || result == KIRINO_SI_PARTIAL)
    result = KIRINO_SI_PARTIAL;
  else if (s == KIRINO_SI_COMPLETE)
    result = KIRINO_SI_COMPLETE;
}
} // namespace

void KirinoSISnapshot::freeze() {
  view.services = services.data();
  view.service_count = services.size();
  view.events = events.data();
  view.event_count = events.size();
  view.sections = sections.data();
  view.section_count = sections.size();
  view.tables = tables.data();
  view.table_count = tables.size();
}

KirinoSISnapshot *KirinoAnalysis::snapshot() const {
  using namespace kirino;
  auto out = std::make_unique<KirinoSISnapshot>();
  auto &v = out->view;
  v.retained_bytes = retained_bytes();
  v.input_bytes = input_bytes;
  v.invalid_sections = invalid_sections;
  v.finished = finished;
  v.terminal_status = terminal;
  std::map<std::pair<uint16_t, uint16_t>, uint16_t> programs;
  if (current_pat) {
    auto found = tables.find(*current_pat);
    if (found != tables.end())
      for (const auto &[n, s] : found->second.published) {
        (void)n;
        broadcast::ProgramAssociationSection pat;
        if (broadcast::parse_program_association_section(bytes(s.raw), pat) ==
            broadcast::TSSectionStatus::accepted)
          for (auto [sid, pid] : pat.programs)
            if (!config.service_id || config.service_id == sid)
              programs[{pat.transport_stream_id, sid}] = pid;
      }
  }
  si::ParseCaps caps;
  caps.max_events = std::min(config.max_events, size_t(512));
  caps.max_sdt_services = 256;
  caps.max_decoded_arib_bytes = 4096;
  uint64_t time_offset = 0;
  for (const auto &[key, t] : tables) {
    auto current = state(t);
    auto *acquisition = key.id == 0                          ? &v.pat_state
                        : key.id == 2                        ? &v.pmt_state
                        : (key.id == 0x42 || key.id == 0x46) ? &v.sdt_state
                        : (key.id == 0x4e || key.id == 0x4f) ? &v.eit_state
                                                             : &v.time_state;
    combine(*acquisition, current);
    out->tables.push_back({key.pid, key.extension, key.id,
                           t.pending.empty() ? t.published_version : t.pending_version,
                           t.pending.empty() ? t.published.size() : t.pending.size(),
                           t.pending.empty() ? t.published.size() : size_t(t.last) + 1, current});
    for (bool published : {true, false})
      for (const auto &[n, s] : published ? t.published : t.pending) {
        out->raw_storage.push_back(s.raw);
        const auto &raw = out->raw_storage.back();
        out->sections.push_back({key.pid, key.extension, key.id,
                                 published ? t.published_version : t.pending_version, n,
                                 uint8_t((key.id == 0x70 || key.id == 0x73) ? 0 : raw[7]),
                                 published, s.offset, raw.data(), raw.size()});
      }
    if (key.id == 0x4e || key.id == 0x4f)
      for (const auto &[n, s] : t.published) {
        auto parsed = si::parse_eit(bytes(s.raw), caps);
        if (!parsed.valid())
          continue;
        for (const auto &event : parsed.snapshot->events) {
          KirinoSIEventView e{};
          e.original_network_id = key.onid;
          e.transport_stream_id = key.tsid;
          e.service_id = key.extension;
          e.event_id = event.event_id;
          e.following = n != 0;
          e.table_id = key.id;
          e.version = t.published_version;
          e.observed_offset = s.offset;
          e.state = current;
          if (event.start_time.state == si::TimeState::valid) {
            const auto &time = event.start_time;
            auto day = std::chrono::sys_days{std::chrono::year{time.year} / time.month / time.day};
            auto sec =
                std::chrono::duration_cast<std::chrono::seconds>(day.time_since_epoch()).count() +
                time.hour * 3600 + time.minute * 60 + time.second - 9 * 3600;
            e.start_time = {sec, 1, 0, true};
          }
          if (event.duration_seconds)
            e.duration = {*event.duration_seconds, 1, 0, true};
          const si::AribString *name = nullptr;
          for (const auto &descriptor : event.descriptors)
            if (descriptor.event_name) {
              name = &*descriptor.event_name;
              if (descriptor.language == std::optional<std::array<char, 3>>{{'j', 'p', 'n'}})
                break;
            }
          if (name)
            e.name = out->text(name->raw);
          out->events.push_back(e);
        }
      }
    if (key.id == 0x70 || key.id == 0x73)
      for (const auto &[n, s] : t.published) {
        (void)n;
        si::TotSnapshot time;
        if ((!v.broadcast_time.valid || s.offset > time_offset) &&
            (key.id == 0x73 ? si::parse_tot(bytes(s.raw), time)
                            : si::parse_tdt(bytes(s.raw), time)) == si::ParseStatus::ok) {
          v.broadcast_time = {time.unix_time_seconds, 1, 0, true};
          time_offset = s.offset;
        }
      }
  }
  for (const auto &[identity, pmt_pid] : programs) {
    auto [tsid, sid] = identity;
    KirinoSIServiceView service{};
    service.transport_stream_id = tsid;
    service.service_id = sid;
    service.state = KIRINO_SI_PARTIAL;
    for (const auto &[key, t] : tables)
      if (key.id == 0x42 && key.extension == tsid)
        for (const auto &[n, s] : t.published) {
          (void)n;
          auto parsed = si::parse_sdt(bytes(s.raw), caps);
          if (!parsed.valid())
            continue;
          for (const auto &entry : parsed.snapshot->services)
            if (entry.service_id == sid) {
              service.original_network_id = key.onid;
              service.has_original_network_id = true;
              if (entry.service_name)
                service.name = out->text(entry.service_name->raw);
              service.state = state(t);
            }
        }
    auto &components = out->component_storage.emplace_back();
    for (const auto &[key, t] : tables)
      if (key.id == 2 && key.pid == pmt_pid && key.extension == sid)
        for (const auto &[n, s] : t.published) {
          (void)n;
          broadcast::ProgramMapSection pmt;
          if (broadcast::parse_program_map_section(bytes(s.raw), pmt) ==
              broadcast::TSSectionStatus::accepted)
            for (const auto &c : pmt.components)
              components.push_back({c.elementary_pid, c.stream_type, c.component_id.has_value(),
                                    c.component_id.value_or(0)});
        }
    service.components = components.data();
    service.component_count = components.size();
    out->services.push_back(service);
  }
  std::sort(out->events.begin(), out->events.end(), [](const auto &a, const auto &b) {
    return std::tie(a.original_network_id, a.transport_stream_id, a.service_id, a.table_id,
                    a.following, a.event_id) < std::tie(b.original_network_id,
                                                        b.transport_stream_id, b.service_id,
                                                        b.table_id, b.following, b.event_id);
  });
  auto partial = [&](uint16_t pid, std::initializer_list<uint8_t> ids, KirinoSIState &acquisition,
                     bool filter_service) {
    auto fragment = assembler.partial_section(pid);
    if (fragment.empty())
      return;
    auto id = std::to_integer<uint8_t>(fragment[0]);
    if (std::find(ids.begin(), ids.end(), id) == ids.end())
      return;
    if (filter_service && config.service_id && fragment.size() >= 5) {
      auto sid = uint16_t((std::to_integer<uint16_t>(fragment[3]) << 8) |
                          std::to_integer<uint16_t>(fragment[4]));
      if (sid != config.service_id)
        return;
    }
    combine(acquisition, KIRINO_SI_PARTIAL);
  };
  partial(0, {0}, v.pat_state, false);
  partial(0x11, {0x42, 0x46}, v.sdt_state, false);
  partial(0x12, {0x4e, 0x4f}, v.eit_state, true);
  partial(0x14, {0x70, 0x73}, v.time_state, false);
  for (auto pid : pmt_pids)
    partial(pid, {2}, v.pmt_state, true);
  out->freeze();
  return out.release();
}
