// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "input/input_internal.hpp"
#include "si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <chrono>
#include <set>
#include <tuple>
using namespace kirino::analysis;

namespace {
KirinoSIAssociationView associate_ts(const KirinoSISubjectView &subject,
                                     std::span<const KirinoSIServiceView> services) {
  KirinoSIAssociationView result{};
  if (subject.kind != KIRINO_TRANSPORT_TS || !subject.actual)
    return result;
  const auto &key = subject.value.ts;
  for (const auto &service : services) {
    if (service.transport.kind != KIRINO_TRANSPORT_TS || !service.id.value ||
        service.transport.value.ts.transport_stream_id != key.transport_stream_id ||
        service.transport.value.ts.service_id != key.service_id ||
        (service.details.ts.has_original_network_id &&
         service.details.ts.original_network_id != key.original_network_id))
      continue;
    if (result.state == KIRINO_SI_ASSOCIATION_BOUND &&
        (result.service.source.value != service.id.source.value ||
         result.service.value != service.id.value))
      return {KIRINO_SI_ASSOCIATION_AMBIGUOUS, {}};
    result = {KIRINO_SI_ASSOCIATION_BOUND, service.id};
  }
  return result;
}

void combine(KirinoSIState &result, KirinoSIState s) {
  if (s == KIRINO_SI_INVALID || result == KIRINO_SI_INVALID)
    result = KIRINO_SI_INVALID;
  else if (s == KIRINO_SI_PARTIAL || result == KIRINO_SI_PARTIAL)
    result = KIRINO_SI_PARTIAL;
  else if (s == KIRINO_SI_COMPLETE)
    result = KIRINO_SI_COMPLETE;
}

KirinoAcquisitionItem acquisition(KirinoSIState state) {
  switch (state) {
  case KIRINO_SI_MISSING:
    return {KIRINO_ACQUISITION_UNOBSERVED, 0};
  case KIRINO_SI_COMPLETE:
    return {KIRINO_ACQUISITION_AVAILABLE, 0};
  case KIRINO_SI_PARTIAL:
    return {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE};
  case KIRINO_SI_INVALID:
    return {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INVALID};
  }
  return {};
}

KirinoSIState legacy(KirinoAcquisitionItem item) {
  if (item.reasons & KIRINO_ACQUISITION_REASON_INVALID)
    return KIRINO_SI_INVALID;
  if (item.state == KIRINO_ACQUISITION_AVAILABLE || item.state == KIRINO_ACQUISITION_ABSENT)
    return KIRINO_SI_COMPLETE;
  return item.state == KIRINO_ACQUISITION_UNOBSERVED ? KIRINO_SI_MISSING : KIRINO_SI_PARTIAL;
}

bool equal(KirinoAcquisitionItem a, KirinoAcquisitionItem b) {
  return a.state == b.state && a.reasons == b.reasons;
}

static_assert(unsigned(kirino::si::extended_issue_conflicting_duplicate) ==
              KIRINO_SI_EXTENDED_CONFLICT);
static_assert(unsigned(kirino::si::extended_issue_missing) == KIRINO_SI_EXTENDED_MISSING);
static_assert(unsigned(kirino::si::SupportStatus::malformed) == KIRINO_SI_DESCRIPTOR_MALFORMED);
static_assert(unsigned(kirino::si::ProfileConformance::error) == KIRINO_SI_PROFILE_ERROR);

void project_event(const kirino::si::Event &event, EventDetails &details, KirinoSIEventView &e) {
  e.details.ts.raw_complete = e.details.ts.text_complete = e.details.ts.descriptors_complete = true;
  auto observe_text = [&](const kirino::si::AribString &text) {
    auto view = text_view(text);
    e.details.ts.text_complete &= view.complete;
    e.details.ts.invalid_text_count += view.invalid_count;
    return view;
  };
  for (const auto &d : event.descriptors) {
    details.descriptors.push_back(
        {d.tag, static_cast<KirinoSIDescriptorSupport>(d.support),
         static_cast<KirinoSIProfileState>(d.profile_conformance), d.profile_issue_flags,
         reinterpret_cast<const uint8_t *>(d.payload.data()), d.payload.size()});
    e.details.ts.descriptors_complete &= d.support == kirino::si::SupportStatus::supported;
    if ((d.tag == 0x4d || d.tag == 0x4e) && d.support != kirino::si::SupportStatus::supported)
      e.details.ts.text_complete = false;
    if (d.tag == 0x4d) {
      KirinoSIShortEventView value{};
      if (d.language)
        std::copy(d.language->begin(), d.language->end(), value.language);
      if (d.event_name)
        value.name = observe_text(*d.event_name);
      if (d.text)
        value.text = observe_text(*d.text);
      details.short_events.push_back(value);
    } else if (d.tag == 0x4e) {
      KirinoSIExtendedFragmentView value{};
      if (d.language)
        std::copy(d.language->begin(), d.language->end(), value.language);
      value.has_numbers = d.descriptor_number && d.last_descriptor_number;
      value.number = d.descriptor_number.value_or(0);
      value.last_number = d.last_descriptor_number.value_or(0);
      if (d.extended_text)
        value.text = observe_text(*d.extended_text);
      auto &items = details.fragment_items.emplace_back();
      for (const auto &item : d.extended_items) {
        auto description = observe_text(item.description), text = observe_text(item.value);
        items.push_back({description, text, text, value.number, value.number,
                         description.complete && text.complete});
      }
      value.items = items.data();
      value.item_count = items.size();
      details.extended_fragments.push_back(value);
    }
    for (const auto &genre : d.content_entries)
      details.genres.push_back({genre.level1, genre.level2, genre.user1, genre.user2});
  }
  for (const auto &group : event.extended_event_groups) {
    KirinoSIExtendedGroupView value{};
    std::copy(group.language.begin(), group.language.end(), value.language);
    value.declared_last_fragment = group.declared_last_descriptor_number;
    value.complete = group.complete;
    value.structurally_valid = group.profile_conformant;
    value.issues = group.issue_flags;
    auto &items = details.group_items.emplace_back();
    for (const auto &item : group.items) {
      auto description = text_view(item.description), text = text_view(item.value),
           joined = text_view(item.joined_value);
      e.details.ts.text_complete &= description.complete && joined.complete;
      items.push_back({description, text, joined, item.first_descriptor_number,
                       item.last_descriptor_number, item.complete});
    }
    value.items = items.data();
    value.item_count = items.size();
    details.extended_groups.push_back(value);
  }
  e.details.ts.short_events = details.short_events.data();
  e.details.ts.short_event_count = details.short_events.size();
  e.details.ts.extended_fragments = details.extended_fragments.data();
  e.details.ts.extended_fragment_count = details.extended_fragments.size();
  e.details.ts.extended_groups = details.extended_groups.data();
  e.details.ts.extended_group_count = details.extended_groups.size();
  e.details.ts.descriptors = details.descriptors.data();
  e.details.ts.descriptor_count = details.descriptors.size();
  e.genres = details.genres.data();
  e.genre_count = details.genres.size();
}

struct ProgramSelection {
  const TableKey &key;
  KirinoServiceID service;
};

std::shared_ptr<Content> build_content(const kirino::analysis::TSState &a,
                                       bool programs_only = false,
                                       const ProgramSelection *only = nullptr) {
  using namespace kirino;
  count_work(Work::collection_build);
  auto out = std::make_shared<Content>();
  for (const auto &[key, t] : a.tables) {
    if (only && key != only->key)
      continue;
    if (key.id == 0x70 || key.id == 0x73)
      continue;
    if (programs_only && key.id != 0 && key.id != 2 && key.id != 0x42)
      continue;
    for (const auto &[n, s] : pf_table(t).published) {
      (void)n;
      out->owners.push_back(s.data);
    }
  }
  std::map<std::pair<uint16_t, uint16_t>, uint16_t> programs;
  if (a.current_pat && !only) {
    auto found = a.tables.find(*a.current_pat);
    if (found != a.tables.end())
      for (const auto &[n, s] : found->second.published) {
        (void)n;
        const auto &pat = std::get<broadcast::ProgramAssociationSection>(s.data->parsed);
        for (auto [sid, pid] : pat.programs)
          if (!a.collection_service() || a.collection_service() == sid)
            programs[{pat.transport_stream_id, sid}] = pid;
      }
  }
  for (const auto &[key, t] : a.tables)
    if ((!only || key == only->key) && !programs_only && (key.id == 0x4e || key.id == 0x4f)) {
      const auto &publication = pf_table(t);
      for (const auto &[n, s] : publication.published) {
        const auto &parsed = std::get<si::EitSnapshot>(s.data->parsed);
        if (!a.accepts_ts_subject(key.tsid, key.extension))
          continue;
        for (const auto &event : parsed.events) {
          KirinoSIEventView e{};
          e.subject.kind = e.source.kind = KIRINO_TRANSPORT_TS;
          e.subject.value.ts.original_network_id = key.onid;
          e.subject.value.ts.transport_stream_id = key.tsid;
          e.subject.value.ts.service_id = key.extension;
          e.event_id = event.event_id;
          e.following = n != 0;
          e.source.value.ts.pid = key.pid;
          e.source.table_id = key.id;
          e.version = publication.published_version;
          e.observed_offset = s.offset;
          e.state = KIRINO_SI_COMPLETE;
          if (event.start_time.state == si::TimeState::valid) {
            const auto &time = event.start_time;
            auto day = std::chrono::sys_days{std::chrono::year{time.year} / time.month / time.day};
            auto seconds =
                std::chrono::duration_cast<std::chrono::seconds>(day.time_since_epoch()).count() +
                time.hour * 3600 + time.minute * 60 + time.second - 9 * 3600;
            e.start_time = {seconds, 1, 0, true};
          }
          if (event.duration_seconds)
            e.duration = {*event.duration_seconds, 1, 0, true};
          e.subject.actual = key.id == 0x4e;
          e.running_status = event.running_status;
          e.free_ca_mode = event.free_ca_mode;
          out->event_details.emplace_back();
          project_event(event, out->event_details.back(), e);
          out->events.push_back(e);
        }
      }
    }
  if (!programs_only && !only)
    for (const auto &[key, table] : a.tables) {
      if (key.id != 0x42 && key.id != 0x46)
        continue;
      for (const auto &[number, section] : pf_table(table).published) {
        (void)number;
        const auto &sdt = std::get<kirino::si::SdtSnapshot>(section.data->parsed);
        for (const auto &service : sdt.services) {
          if (!a.accepts_ts_subject(sdt.transport_stream_id, service.service_id))
            continue;
          if (a.collection_service() && service.service_id != a.collection_service())
            continue;
          KirinoSIServiceDetailsView v{};
          v.subject.kind = v.source.kind = KIRINO_TRANSPORT_TS;
          v.source.value.ts.pid = key.pid;
          v.source.table_id = key.id;
          v.subject.value.ts.original_network_id = sdt.original_network_id;
          v.subject.value.ts.transport_stream_id = sdt.transport_stream_id;
          v.subject.value.ts.service_id = service.service_id;
          v.subject.actual = sdt.actual;
          v.service_type = service.service_type;
          v.has_service_type = service.service_name.has_value();
          v.eit_schedule = service.eit_schedule;
          v.eit_present_following = service.eit_present_following;
          v.free_ca_mode = service.free_ca_mode;
          v.running_status = service.running_status;
          v.version = table.published_version;
          v.observed_offset = section.offset;
          if (service.provider_name)
            v.provider = text_view(*service.provider_name);
          if (service.service_name)
            v.name = text_view(*service.service_name);
          out->service_details.push_back(v);
        }
      }
    }
  for (const auto &[identity, pmt_pid] : programs) {
    auto [tsid, sid] = identity;
    KirinoSIServiceView service{};
    service.transport.kind = KIRINO_TRANSPORT_TS;
    service.transport.value.ts.transport_stream_id = tsid;
    service.transport.value.ts.service_id = sid;
    service.details.ts.pmt_pid = pmt_pid;
    const auto &pat = a.tables.at(*a.current_pat);
    if (pat.identities) {
      for (const auto &[service_id, identity] : pat.identities->services)
        if (service_id == sid)
          service.id = identity;
    } else
      service.id = a.identity->catalog->service(a.roster_owner, {tsid, sid});
    if (!a.accepts_service(service.id))
      continue;
    service.state = KIRINO_SI_PARTIAL;
    for (const auto &[key, t] : a.tables)
      if (key.id == 0x42 && key.extension == tsid)
        for (const auto &[n, s] : t.published) {
          (void)n;
          const auto &parsed = std::get<si::SdtSnapshot>(s.data->parsed);
          for (const auto &entry : parsed.services)
            if (entry.service_id == sid) {
              service.details.ts.original_network_id = key.onid;
              service.details.ts.has_original_network_id = true;
              if (entry.service_name)
                service.name = text_view(*entry.service_name);
              service.state = KIRINO_SI_COMPLETE;
            }
        }
    auto &components = out->component_storage.emplace_back();
    std::set<uint16_t> component_pids;
    for (const auto &[key, t] : a.tables)
      if (key.id == 2 && key.pid == pmt_pid && key.extension == sid)
        for (const auto &[n, s] : t.published) {
          service.details.ts.pmt_version = t.published_version;
          (void)n;
          const auto &pmt = std::get<broadcast::ProgramMapSection>(s.data->parsed);
          for (const auto &c : pmt.components) {
            if (!component_pids.insert(c.elementary_pid).second)
              continue;
            KirinoSIComponentView component{};
            component.transport.kind = KIRINO_TRANSPORT_TS;
            component.transport.value.ts = {service.details.ts.original_network_id,
                                            tsid,
                                            sid,
                                            pmt_pid,
                                            c.elementary_pid,
                                            service.details.ts.has_original_network_id,
                                            c.stream_type};
            component.has_component_tag = c.component_id.has_value();
            component.component_tag = c.component_id.value_or(0);
            component.details.ts.has_data_component_id = c.data_component_id.has_value();
            component.details.ts.data_component_id = c.data_component_id.value_or(0);
            component.details.ts.has_caption_timing = c.caption_timing.has_value();
            component.details.ts.caption_timing = c.caption_timing.value_or(0);
            if (t.identities) {
              if (!service.id.value)
                service.id = t.identities->service;
              for (const auto &proof : t.identities->tracks)
                if (proof.pid == c.elementary_pid && proof.stream_type == c.stream_type) {
                  component.id = proof.id;
                  component.observed_offset = proof.offset;
                  component.has_observed_offset = proof.id.value != 0;
                  break;
                }
            } else {
              const auto proof = a.identity->catalog->track(
                  a.roster_owner, {{tsid, sid}, c.elementary_pid, c.stream_type});
              component.id = proof.id;
              component.observed_offset = proof.offset;
              component.has_observed_offset = proof.id.value != 0;
            }
            component.languages = c.languages.data();
            component.language_count = c.languages.size();
            component.has_main_component = c.main_component.has_value();
            component.main_component = c.main_component.value_or(false);
            switch (c.audio_component_type.value_or(0)) {
            case 1:
              component.declared_audio_layout = KIRINO_AUDIO_MONO;
              break;
            case 2:
              component.declared_audio_layout = KIRINO_AUDIO_DUAL_MONO;
              break;
            case 3:
              component.declared_audio_layout = KIRINO_AUDIO_STEREO;
              break;
            case 9:
              component.declared_audio_layout = KIRINO_AUDIO_SURROUND_5_1;
              break;
            default:
              break;
            }
            components.push_back(component);
          }
        }
    service.components = components.data();
    service.component_count = components.size();
    out->services.push_back(service);
  }
  for (auto &detail : out->service_details)
    detail.association = associate_ts(detail.subject, out->services);
  for (auto &event : out->events)
    event.association = only ? KirinoSIAssociationView{KIRINO_SI_ASSOCIATION_BOUND, only->service}
                             : associate_ts(event.subject, out->services);
  std::sort(out->events.begin(), out->events.end(), [](const auto &a, const auto &b) {
    return std::tie(a.subject.value.ts.original_network_id, a.subject.value.ts.transport_stream_id,
                    a.subject.value.ts.service_id, a.source.value.ts.pid, a.source.table_id,
                    a.following, a.event_id) <
           std::tie(b.subject.value.ts.original_network_id, b.subject.value.ts.transport_stream_id,
                    b.subject.value.ts.service_id, b.source.value.ts.pid, b.source.table_id,
                    b.following, b.event_id);
  });
  out->account(a.budget);
  return out;
}

std::shared_ptr<Roster> build_roster(const kirino::analysis::TSState &a, bool raw,
                                     const Content &content) {
  auto out = std::make_shared<Roster>();
  for (const auto &[key, t] : a.tables) {
    out->tables.push_back({key.pid, key.extension, key.id,
                           t.pending.empty() ? t.published_version : t.pending_version,
                           t.pending.empty() ? t.published.size() : t.pending.size(),
                           t.pending.empty() ? t.published.size() : size_t(t.last) + 1,
                           table_state(t)});
    if (key.id == 0x4e || key.id == 0x4f) {
      if (!a.accepts_ts_subject(key.tsid, key.extension))
        continue;
      const auto &pair = pf_table(t);
      for (uint8_t n : {0, 1}) {
        KirinoSIProgramView p{};
        p.subject.kind = p.source.kind = KIRINO_TRANSPORT_TS;
        p.source.table_id = key.id;
        p.subject.value.ts.original_network_id = key.onid;
        p.subject.value.ts.transport_stream_id = key.tsid;
        p.subject.value.ts.service_id = key.extension;
        p.subject.actual = key.id == 0x4e;
        p.following = n != 0;
        p.source.value.ts.pid = key.pid;
        p.acquisition = acquisition(pf_table_state(t));
        if (pair.conflict)
          p.acquisition.reasons |= KIRINO_ACQUISITION_REASON_CONFLICT;
        if (auto found = pair.published.find(n); found != pair.published.end()) {
          const auto &section = found->second;
          p.has_publication = true;
          p.version = pair.published_version;
          p.observed_offset = section.offset;
          p.event_count = std::get<kirino::si::EitSnapshot>(section.data->parsed).events.size();
          if (p.acquisition.state == KIRINO_ACQUISITION_AVAILABLE && p.event_count == 0)
            p.acquisition.state = KIRINO_ACQUISITION_ABSENT;
        } else if (p.acquisition.state == KIRINO_ACQUISITION_AVAILABLE) {
          p.acquisition = {KIRINO_ACQUISITION_UNOBSERVED, 0};
        }
        if (a.stale_kinds & (1u << 3))
          p.acquisition.state = KIRINO_ACQUISITION_STALE;
        if (a.limited_kinds & (1u << 3)) {
          p.acquisition.reasons |= KIRINO_ACQUISITION_REASON_LIMIT;
          if (p.acquisition.state == KIRINO_ACQUISITION_AVAILABLE ||
              p.acquisition.state == KIRINO_ACQUISITION_ABSENT)
            p.acquisition.state = KIRINO_ACQUISITION_PARTIAL;
        }
        p.association = associate_ts(p.subject, content.services);
        out->programs.push_back(p);
      }
    }
    if (!raw)
      continue;
    for (bool published : {true, false})
      for (const auto &[n, s] : published ? t.published : t.pending) {
        out->owners.push_back(s.data);
        out->sections.push_back(
            {key.pid, key.extension, key.id, published ? t.published_version : t.pending_version, n,
             uint8_t((key.id == 0x70 || key.id == 0x73) ? 0 : std::to_integer<uint8_t>(s.raw()[7])),
             published, s.offset, reinterpret_cast<const uint8_t *>(s.raw().data()),
             s.raw().size()});
      }
  }
  out->account(a.budget);
  return out;
}
} // namespace

namespace kirino::analysis {
KirinoSIState table_state(const TableState &t) {
  return t.invalid              ? KIRINO_SI_INVALID
         : !t.pending.empty()   ? KIRINO_SI_PARTIAL
         : !t.published.empty() ? KIRINO_SI_COMPLETE
                                : KIRINO_SI_MISSING;
}
} // namespace kirino::analysis

KirinoAcquisitionSummary TSState::state_summary(bool include_fragments) const {
  std::array<KirinoSIState, 5> states{};
  std::array<uint32_t, 5> reasons{};
  const auto relevant = [&](const TableKey &key, const Table &table) {
    if (!std::holds_alternative<selection::Canonical>(selection))
      return true;
    if (key.id == 0x4e || key.id == 0x4f)
      return matches_selection(identity->catalog->service(roster_owner, {key.tsid, key.extension}));
    if (key.id != 0x42 && key.id != 0x46)
      return true;
    if (!matches_selection(identity->catalog->service(roster_owner, {key.extension, selected_sid})))
      return false;
    const auto contains = [&](const auto &sections) {
      for (const auto &[number, section] : sections)
        for (const auto &service : std::get<kirino::si::SdtSnapshot>(section.data->parsed).services)
          if (service.service_id == selected_sid)
            return true;
      return false;
    };
    return contains(table.published) || contains(table.pending);
  };
  for (const auto &[key, t] : tables) {
    if (!relevant(key, t))
      continue;
    unsigned kind = key.id == 0                          ? 0
                    : key.id == 2                        ? 1
                    : (key.id == 0x42 || key.id == 0x46) ? 2
                    : (key.id == 0x4e || key.id == 0x4f) ? 3
                                                         : 4;
    combine(states[kind], kind == 3 ? pf_table_state(t) : table_state(t));
    if (kind == 3 ? pf_table(t).conflict : t.conflict)
      reasons[kind] |= KIRINO_ACQUISITION_REASON_CONFLICT;
  }
  if (include_fragments)
    for (const auto &[pid, kind] : partial_kinds) {
      (void)pid;
      combine(states[kind], KIRINO_SI_PARTIAL);
    }
  auto next = summary;
  std::array<KirinoAcquisitionItem *, 5> items{&next.inventory, &next.components, &next.services,
                                               &next.events, &next.clock};
  for (size_t i = 0; i < items.size(); ++i) {
    *items[i] = acquisition(states[i]);
    items[i]->reasons |= reasons[i];
    if (stale_kinds & (1u << i))
      items[i]->state = KIRINO_ACQUISITION_STALE;
    if (limited_kinds & (1u << i)) {
      items[i]->reasons |= KIRINO_ACQUISITION_REASON_LIMIT;
      if (items[i]->state == KIRINO_ACQUISITION_UNOBSERVED ||
          items[i]->state == KIRINO_ACQUISITION_AVAILABLE)
        items[i]->state = KIRINO_ACQUISITION_PARTIAL;
    }
  }
  if (next.events.state == KIRINO_ACQUISITION_AVAILABLE) {
    bool actual_pair = false, all_actual_pairs = true, all_empty = true;
    for (const auto &[key, table] : tables) {
      if (key.id != 0x4e && key.id != 0x4f)
        continue;
      if (!relevant(key, table))
        continue;
      if (key.id == 0x4e) {
        bool pair = pf_table(table).published.contains(0) && pf_table(table).published.contains(1);
        actual_pair |= pair;
        all_actual_pairs &= pair;
      }
      for (const auto &[number, section] : pf_table(table).published) {
        (void)number;
        if (!std::get<kirino::si::EitSnapshot>(section.data->parsed).events.empty())
          all_empty = false;
      }
    }
    if (actual_pair && all_actual_pairs && all_empty)
      next.events.state = KIRINO_ACQUISITION_ABSENT;
  }
  next.finished = finished;
  next.terminal_status = terminal;
  return next;
}

KirinoServiceSelectionInfo TSState::service_selection(uint16_t sid) const {
  KirinoServiceSelectionInfo result{
      {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE}, {}, summary.observation};
  if (selection_retired) {
    result.acquisition = {KIRINO_ACQUISITION_STALE, 0};
    return result;
  }
  if (!identity || !current_pat || !sid)
    return result;
  const auto selected = identity->catalog->service(roster_owner, {current_pat->extension, sid});
  if (!selected.value || !matches_selection(selected))
    return result;
  const auto pat = tables.find(*current_pat);
  if (pat == tables.end())
    return result;
  for (const auto &[number, section] : pat->second.published)
    for (const auto &[service, pid] :
         std::get<kirino::broadcast::ProgramAssociationSection>(section.data->parsed).programs)
      if (service == sid)
        for (const auto &[key, table] : tables)
          if (key.id == 2 && key.pid == pid && key.extension == sid &&
              table_state(table) == KIRINO_SI_COMPLETE) {
            result.acquisition = {KIRINO_ACQUISITION_AVAILABLE, 0};
            result.selected_service = selected;
            return result;
          }
  return result;
}

void TSState::refresh_state() {
  auto next = state_summary(true);
  if (identity && current_pat) {
    const auto selected =
        identity->catalog->service(roster_owner, {current_pat->extension, selected_sid});
    if (const auto *canonical = std::get_if<selection::Canonical>(&selection)) {
      if (!selected.value || selected.value != canonical->value.value)
        selection_retired = true;
    }
  }
  next.selection = service_selection(selected_sid);
  if (!selected_sid && !selection_retired)
    next.selection.acquisition = next.inventory;
  const auto published = state_summary(false);
  const bool publication_changed = !equal(published_services_state, published.services) ||
                                   !equal(published_events_state, published.events);
  published_services_state = published.services;
  published_events_state = published.events;
  if (publication_changed || !equal(summary.inventory, next.inventory) ||
      !equal(summary.components, next.components) || !equal(summary.services, next.services) ||
      !equal(summary.events, next.events) || !equal(summary.clock, next.clock) ||
      summary.finished != next.finished ||
      !equal(summary.selection.acquisition, next.selection.acquisition) ||
      summary.selection.selected_service.source.value !=
          next.selection.selected_service.source.value ||
      summary.selection.selected_service.value != next.selection.selected_service.value ||
      summary.selection.observation.source.value != next.selection.observation.source.value ||
      summary.selection.observation.acquisition_epoch !=
          next.selection.observation.acquisition_epoch ||
      summary.terminal_status != next.terminal_status) {
    ++next.state_revision;
    typed_roster_cache.reset();
    raw_roster_cache.reset();
  }
  summary = next;
}

void TSState::changed(bool content) {
  ++roster_revision;
  typed_roster_cache.reset();
  raw_roster_cache.reset();
  catalog_sections = 0;
  for (const auto &[key, t] : tables) {
    (void)key;
    std::set<const SectionData *> sections;
    for (const auto *publication : {static_cast<const TableState *>(&t), &pf_table(t)})
      for (const auto *parts : {&publication->published, &publication->pending})
        for (const auto &[number, section] : *parts) {
          (void)number;
          sections.insert(section.data.get());
        }
    catalog_sections += sections.size();
  }
  if (content) {
    ++summary.content_revision;
    ++collection_revision;
    summary.typed_content_revision = collection_revision;
    content_cache.reset();
  }
  refresh_state();
}

std::shared_ptr<const Content> TSState::pf_content(const TableKey &key, KirinoServiceID service) {
  const ProgramSelection selection{key, service};
  return build_content(*this, false, &selection);
}

std::shared_ptr<const Content> TSState::published_content() {
  if (!content_cache || content_cache_revision != collection_revision) {
    content_cache = build_content(*this);
    content_cache_revision = collection_revision;
  }
  return content_cache;
}

std::shared_ptr<const Content> TSState::program_content() {
  if (!program_cache || program_cache_revision != media_content_revision) {
    program_cache = build_content(*this, true);
    program_cache_revision = media_content_revision;
  }
  return program_cache;
}

void TSState::remember_programs(uint64_t offset, uint16_t first_service) {
  if (!program_history_enabled)
    return;
  while (program_history.size() >= 32)
    program_history.pop_front();
  kirino::analysis::ProgramPublication publication{program_content(), summary.observation, offset};
  program_history.push_back(publication);
  if (preparing_programs && first_service && !initial_programs.contains(first_service))
    initial_programs.emplace(first_service, std::move(publication));
}

void TSState::enable_program_history() {
  program_history_enabled = preparing_programs = true;
  if (current_pat)
    remember_programs(next_offset);
}

KirinoSISnapshot *TSState::snapshot(uint32_t flags) {
  auto out = std::make_unique<KirinoSISnapshot>();
  out->reservation =
      std::make_unique<Reservation>(budget, Usage{0, 0, sizeof(KirinoSISnapshot) + 64, 1});
  auto &roster = flags & KIRINO_SNAPSHOT_RAW ? raw_roster_cache : typed_roster_cache;
  for (;;) {
    try {
      out->content = published_content();
      if (clocks)
        out->pf_history = clocks->history();
      if (!roster)
        roster = build_roster(*this, flags & KIRINO_SNAPSHOT_RAW, *out->content);
      break;
    } catch (const Limit &) {
      // Historical PTS receipts share the parsed budget with current SI.
      // Keep the newest receipt and externally owned immutable values.
      if (!clocks || !clocks->reclaim_points())
        throw;
    }
  }
  out->roster = roster;
  auto &v = out->view;
  v.services = out->content->services.data();
  v.service_count = out->content->services.size();
  v.events = out->content->events.data();
  v.event_count = out->content->events.size();
  v.tables = roster->tables.data();
  v.table_count = roster->tables.size();
  v.programs = roster->programs.data();
  v.program_count = roster->programs.size();
  v.service_details = out->content->service_details.data();
  v.service_details_count = out->content->service_details.size();
  v.sections = roster->sections.data();
  v.section_count = roster->sections.size();
  v.inventory_state = legacy(summary.inventory);
  v.components_state = legacy(summary.components);
  v.published_services = published_services_state;
  v.published_events = published_events_state;
  v.sdt_state = legacy(summary.services);
  v.eit_state = legacy(summary.events);
  v.time_state = legacy(summary.clock);
  v.broadcast_time = broadcast_time;
  v.retained_bytes = retained_bytes();
  v.input_bytes = input_bytes;
  v.invalid_sections = invalid_sections;
  v.finished = finished;
  v.terminal_status = terminal;
  v.acquisition = summary;
  v.raw_sections = {flags & KIRINO_SNAPSHOT_RAW ? KIRINO_ACQUISITION_AVAILABLE
                                                : KIRINO_ACQUISITION_UNOBSERVED,
                    0};
  return out.release();
}

KirinoStatus kirino::analysis::reserve_copied_bytes(std::shared_ptr<Budget> budget, size_t bytes,
                                                    KirinoInformationBytes **out) {
  if (out)
    *out = nullptr;
  if (!budget || !out || bytes > SIZE_MAX - sizeof(KirinoInformationBytes) - 64)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto reservation = std::make_unique<Reservation>(
        std::move(budget), Usage{0, 0, bytes + sizeof(KirinoInformationBytes) + 64, 0});
    auto p = std::make_unique<KirinoInformationBytes>();
    p->reservation = std::move(reservation);
    *out = p.release();
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_si_reserve_copied_bytes(const KirinoSISnapshot *si, size_t bytes,
                                                       KirinoInformationBytes **out) {
  return reserve_copied_bytes(si ? si->reservation->budget : nullptr, bytes, out);
}

extern "C" size_t kirino_si_available_copied_bytes(const KirinoSISnapshot *si) {
  if (!si)
    return 0;
  auto &budget = *si->reservation->budget;
  auto used = budget.usage().storage;
  const auto remaining = std::min(budget.max_storage - used, budget.retained->available());
  constexpr auto envelope = sizeof(KirinoInformationBytes) + 64;
  return remaining > envelope ? remaining - envelope : 0;
}

extern "C" void kirino_information_bytes_release(KirinoInformationBytes *p) { delete p; }
