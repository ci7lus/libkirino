// SPDX-License-Identifier: MPL-2.0
#include "catalog.hpp"
#include "si/detail/section_crc.hpp"
#include "si/detail/storage_cost.hpp"
#include <algorithm>

namespace kirino::broadcast {
using kirino::storage::heap;

namespace {
uint8_t u8(std::byte b) { return std::to_integer<uint8_t>(b); }

uint16_t u16(const std::byte *p) { return uint16_t((u8(p[0]) << 8) | u8(p[1])); }

bool newer(uint8_t a, uint8_t b) {
  auto n = (a - b) & 31;
  return n && n < 16;
}

KirinoBroadcastBXMLView bxml_view(const AdditionalAribBXMLInfo &b) {
  KirinoBroadcastBXMLView v{};
  v.present = true;
  v.entry_point = b.entry_point;
  v.transmission_format = b.transmission_format;
  if (b.entry_point_info) {
    auto &e = *b.entry_point_info;
    v.has_entry_info = true;
    v.auto_start = e.auto_start;
    v.document_resolution = e.document_resolution;
    v.use_xml = e.use_xml;
    v.default_version = e.default_version;
    v.independent = e.independent;
    v.style_for_tv = e.style_for_tv;
    v.bml_major_version = e.bml_major_version;
    v.bml_minor_version = e.bml_minor_version;
    v.has_bxml_version = e.bxml_major_version.has_value();
    v.bxml_major_version = e.bxml_major_version.value_or(0);
    v.bxml_minor_version = e.bxml_minor_version.value_or(0);
  }
  if (b.carousel_info) {
    auto &c = *b.carousel_info;
    v.has_carousel_info = true;
    v.data_event_id = c.data_event_id;
    v.event_section = c.event_section;
    v.on_demand_retrieval = c.on_demand_retrieval;
    v.file_storable = c.file_storable;
    v.start_priority = c.start_priority;
  }
  return v;
}

template <class T> KirinoBroadcastCarouselView carousel_view(const T &c) {
  KirinoBroadcastCarouselView v{};
  v.component_tag = c.component_tag;
  if constexpr (requires { c.event_section_flag; })
    v.event_section = c.event_section_flag;
  if constexpr (requires { c.num_modules; }) {
    v.stored = true;
    v.has_data_event_count = c.num_data_event.has_value();
    v.data_event_count = c.num_data_event.value_or(0);
    v.has_module_count = c.num_modules.has_value();
    v.module_count = c.num_modules.value_or(0);
    v.has_resource_count = c.num_resources.has_value();
    v.resource_count = c.num_resources.value_or(0);
    v.has_compressed_size = c.compressed_component_size.has_value();
    v.compressed_size = c.compressed_component_size.value_or(0);
  }
  v.has_component_size = c.component_size.has_value();
  v.component_size = c.component_size.value_or(0);
  v.has_transaction_id = c.transaction_id.has_value();
  v.transaction_id = c.transaction_id.value_or(0);
  v.has_timeout_dii = c.timeout_value_dii.has_value();
  v.timeout_dii = c.timeout_value_dii.value_or(0);
  v.has_leak_rate = c.leak_rate.has_value();
  v.leak_rate = c.leak_rate.value_or(0);
  return v;
}

KirinoBroadcastDataContentView
data_content_view(const si::DataContentInfo &d,
                  std::vector<KirinoBroadcastCarouselView> &carousels) {
  KirinoBroadcastDataContentView v{};
  v.present = v.valid = true;
  v.data_component_id = d.data_component_id;
  v.entry_component = d.entry_component;
  v.selector_bytes = reinterpret_cast<const uint8_t *>(d.selector_bytes.data());
  v.selector_size = d.selector_bytes.size();
  if (d.selector_info) {
    auto &s = *d.selector_info;
    v.has_selector = true;
    v.selector_parsed = s.parsed;
    v.selector_issues = s.issue_flags;
    v.transmission_format = s.transmission_format;
    v.document_resolution = s.document_resolution;
    v.auto_start = s.auto_start_flag;
    v.use_xml = s.use_xml;
    v.default_version = s.default_version_flag;
    v.independent = s.independent_flag;
    v.style_for_tv = s.style_for_tv_flag;
    v.has_bml_version = s.bml_major_version.has_value();
    v.bml_major_version = s.bml_major_version.value_or(0);
    v.bml_minor_version = s.bml_minor_version.value_or(0);
    v.has_bxml_version = s.bxml_major_version.has_value();
    v.bxml_major_version = s.bxml_major_version.value_or(0);
    v.bxml_minor_version = s.bxml_minor_version.value_or(0);
    for (auto &c : s.carousels)
      carousels.push_back(carousel_view(c));
    for (auto &c : s.stored_carousels)
      carousels.push_back(carousel_view(c));
    v.carousels = carousels.data();
    v.carousel_count = carousels.size();
  }
  return v;
}

KirinoBroadcastDescriptorView descriptor_view(const TSBITDescriptorObservation &d) {
  return {d.tag, reinterpret_cast<const uint8_t *>(d.bytes.data()), d.bytes.size()};
}
} // namespace

Catalog::Catalog(std::shared_ptr<BroadcastBudget> budget, KirinoBroadcastLimits limits,
                 CatalogRequest request)
    : budget_(std::move(budget)), limits_(limits), request_(std::move(request)) {
  auto empty = std::make_shared<CatalogContent>();
  empty->lease = budget_->reserve(sizeof(CatalogContent));
  empty->lease->commit_metadata(sizeof(CatalogContent));
  content = std::move(empty);
}

bool Catalog::current_components() const {
  if (!pat_complete_ || !tsid_)
    return false;
  auto pat = tables_.find({0, 0, *tsid_});
  if (pat == tables_.end() || pat->second.published.empty() || !pat->second.pending.empty() ||
      pat->second.invalid || pat->second.conflict)
    return false;
  for (const auto &[service, pid] : routes_) {
    (void)pid;
    if (!current_service(service))
      return false;
  }
  return true;
}

bool Catalog::current_service(uint16_t service) const {
  if (!pat_complete_ || !tsid_)
    return false;
  auto complete = [&](Key key) {
    auto found = tables_.find(key);
    return found != tables_.end() && !found->second.published.empty() &&
           found->second.pending.empty() && !found->second.invalid && !found->second.conflict;
  };
  auto route = routes_.find(service);
  return route != routes_.end() && complete({0, 0, *tsid_}) &&
         complete({route->second, 2, service});
}

bool Catalog::requested_service(uint16_t id) const {
  return request_.services.empty() ||
         std::binary_search(request_.services.begin(), request_.services.end(), id);
}

bool Catalog::requested_component(uint8_t tag) const {
  return request_.components.empty() ||
         std::binary_search(request_.components.begin(), request_.components.end(), tag);
}

TSSectionStatus Catalog::accept(const TSSectionObservation &input,
                                std::shared_ptr<const analysis::SectionData> receipt,
                                KirinoServiceID service) {
  const auto &w = input.bytes;
  if (w.size() < 12)
    return TSSectionStatus::malformed;
  auto id = u8(w[0]);
  if (!((input.pid == 0 && id == 0) || (input.pid == 0x24 && id == 0xc4) ||
        (input.pid == 0x11 && id == 0x42) || id == 2))
    return TSSectionStatus::unsupported;
  auto ext = u16(w.data() + 3);
  if (id == 0x42 && (!tsid_ || ext != *tsid_))
    return TSSectionStatus::unsupported;
  if (id == 2 &&
      (!requested_service(ext) || !routes_.contains(ext) || routes_.at(ext) != input.pid))
    return TSSectionStatus::unsupported;
  if (w.size() != size_t(((u8(w[1]) & 15) << 8) | u8(w[2])) + 3 || !section_crc_valid(w))
    return TSSectionStatus::malformed;
  if (!(u8(w[5]) & 1))
    return TSSectionStatus::unsupported;
  auto version = uint8_t((u8(w[5]) >> 1) & 31), number = u8(w[6]), last = u8(w[7]);
  if (number > last)
    return TSSectionStatus::malformed;
  Key key{input.pid, id, ext};
  if (!tables_.contains(key) && tables_.size() >= limits_.max_services * 3 + 2)
    throw api::Error{KIRINO_LIMIT};
  CatalogTable empty;
  auto found = tables_.find(key);
  auto &prior = found == tables_.end() ? empty : found->second;
  auto same = [&](const auto &parts) {
    auto f = parts.find(number);
    return f != parts.end() && f->second->wire == w;
  };
  if (!prior.published.empty() && version == prior.version) {
    if (same(prior.published) && prior.published.size() == size_t(last) + 1) {
      if (prior.invalid && !prior.conflict) {
        prior.reobserved.insert(number);
        if (prior.reobserved.size() == prior.published.size()) {
          prior.invalid = false;
          prior.reobserved.clear();
          ++state_revision;
        }
      }
      return TSSectionStatus::duplicate;
    }
    prior.conflict = prior.invalid = true;
    ++state_revision;
    return TSSectionStatus::conflict;
  }
  if (!prior.published.empty() && !newer(version, prior.version))
    return TSSectionStatus::stale;
  if (!prior.pending.empty() && prior.pending_version != version) {
    if (!newer(version, prior.pending_version))
      return TSSectionStatus::stale;
    prior.pending.clear();
    prior.conflict = false;
  }
  if (!prior.pending.empty()) {
    if (prior.last != last || (prior.pending.contains(number) && !same(prior.pending))) {
      prior.conflict = prior.invalid = true;
      ++state_revision;
      return TSSectionStatus::conflict;
    }
    if (same(prior.pending))
      return TSSectionStatus::duplicate;
  }
  auto node = std::make_shared<CatalogSection>();
  node->lease = budget_->reserve(sizeof(CatalogSection) + w.size() * 256 + 16384);
  node->wire = w;
  node->service = service;
  node->receipt = std::move(receipt);
  if (!node->receipt) {
    if (id == 0) {
      ProgramAssociationSection p;
      if (parse_program_association_section(w, p) != TSSectionStatus::accepted)
        return TSSectionStatus::malformed;
      node->parsed = std::move(p);
    } else if (id == 2) {
      ProgramMapSection p;
      if (parse_program_map_section(w, p) != TSSectionStatus::accepted)
        return TSSectionStatus::malformed;
      node->parsed = std::move(p);
    } else if (id == 0xc4) {
      auto parsed = parse_ts_bit_section(w);
      if (!parsed.valid())
        return TSSectionStatus::malformed;
      node->parsed = std::move(*parsed.section);
    } else {
      auto parsed = si::parse_sdt(w);
      if (!parsed.valid())
        return TSSectionStatus::malformed;
      node->parsed = std::move(*parsed.snapshot);
    }
  }
  node->lease->commit_metadata(
      sizeof(CatalogSection) + 256 + node->wire.capacity() +
      (node->receipt ? 0 : std::visit([](const auto &p) { return heap(p); }, node->parsed)));
  auto &t = found == tables_.end() ? tables_.try_emplace(key).first->second : found->second;
  if (t.pending.empty()) {
    t.pending_version = version;
    t.last = last;
    t.invalid = false;
  }
  t.pending.emplace(number, std::move(node));
  ++state_revision;
  if (t.conflict || t.pending.size() != size_t(last) + 1)
    return TSSectionStatus::incomplete;
  // Validate all membership before replacing the last complete publication.
  if (id == 2) {
    std::set<uint16_t> pids;
    std::set<uint8_t> tags;
    auto pcr = t.pending.begin()->second->get<ProgramMapSection>().pcr_pid;
    for (auto &[n, part] : t.pending) {
      (void)n;
      const auto &p = part->get<ProgramMapSection>();
      if (p.pcr_pid != pcr) {
        t.conflict = true;
        return TSSectionStatus::conflict;
      }
      for (const auto &c : p.components)
        if (pids.size() >= limits_.max_components || !pids.insert(c.elementary_pid).second ||
            (c.component_id && !tags.insert(*c.component_id).second)) {
          t.conflict = true;
          return TSSectionStatus::conflict;
        }
    }
  }
  std::map<uint16_t, uint16_t> next_routes;
  if (id == 0) {
    std::set<uint16_t> services;
    for (const auto &[n, part] : t.pending) {
      (void)n;
      for (auto [sid, pid] : part->get<ProgramAssociationSection>().programs) {
        if (!services.insert(sid).second) {
          t.conflict = true;
          return TSSectionStatus::conflict;
        }
        if (sid && requested_service(sid)) {
          if (next_routes.size() >= limits_.max_services)
            throw api::Error{KIRINO_LIMIT};
          next_routes.emplace(sid, pid);
        }
      }
    }
  }
  t.published = std::move(t.pending);
  t.pending.clear();
  t.version = version;
  t.invalid = false;
  dirty_ = true;
  if (id == 0) {
    tsid_ = ext;
    routes_ = std::move(next_routes);
    pat_complete_ = true;
    for (auto it = tables_.begin(); it != tables_.end();) {
      auto [pid, table_id, service] = it->first;
      if (table_id == 2 && (!routes_.contains(service) || routes_.at(service) != pid))
        it = tables_.erase(it);
      else
        ++it;
    }
  } else if (id == 0x42) {
    onids_.clear();
    for (auto &[n, part] : t.published) {
      (void)n;
      const auto &s = part->get<si::SdtSnapshot>();
      for (const auto &v : s.services)
        onids_[v.service_id] = s.original_network_id;
    }
  }
  return TSSectionStatus::accepted;
}

std::shared_ptr<const ServiceContent> Catalog::service_content(uint16_t id, const CatalogTable &t) {
  auto s = std::make_shared<ServiceContent>();
  size_t wire = 0;
  for (const auto &[n, part] : t.published) {
    (void)n;
    wire += part->wire.size();
  }
  s->lease = budget_->reserve(sizeof(ServiceContent) + wire * 256 + 16384);
  s->view.service_id = id;
  s->view.pmt_pid = routes_.at(id);
  s->view.version = t.version;
  s->view.has_original_network_id = onids_.contains(id);
  if (s->view.has_original_network_id)
    s->view.original_network_id = onids_.at(id);
  for (auto &[n, part] : t.published) {
    (void)n;
    s->sections.push_back(part);
    for (const auto &d : part->get<ProgramMapSection>().descriptors)
      s->program_descriptors.push_back(
          {d.tag, reinterpret_cast<const uint8_t *>(d.payload.data()), d.payload.size()});
    for (const auto &c : part->get<ProgramMapSection>().components) {
      if (!c.data_component_id || (c.component_id && !requested_component(*c.component_id)))
        continue;
      KirinoBroadcastComponentView v{};
      v.service = part->service;
      v.service_id = id;
      v.pmt_pid = s->view.pmt_pid;
      v.pid = c.elementary_pid;
      v.pmt_version = t.version;
      v.stream_type = c.stream_type;
      v.has_component_tag = c.component_id.has_value();
      v.component_tag = c.component_id.value_or(0);
      v.has_data_component_id = true;
      v.data_component_id = *c.data_component_id;
      if (c.bxml_info)
        v.bxml = bxml_view(*c.bxml_info);
      s->descriptors.emplace_back();
      for (const auto &d : c.descriptors) {
        s->descriptors.back().push_back(
            {d.tag, reinterpret_cast<const uint8_t *>(d.payload.data()), d.payload.size()});
        if (d.tag == 0xc7)
          v.data_content.present = true;
      }
      v.descriptors = s->descriptors.back().data();
      v.descriptor_count = s->descriptors.back().size();
      s->carousels.emplace_back();
      if (c.data_content_info)
        v.data_content = data_content_view(*c.data_content_info, s->carousels.back());
      s->components.push_back(v);
    }
  }
  s->view.components = s->components.data();
  s->view.component_count = s->components.size();
  s->view.descriptors = s->program_descriptors.data();
  s->view.descriptor_count = s->program_descriptors.size();
  s->lease->commit_metadata(sizeof(ServiceContent) + 64 + heap(*s));
  return s;
}

std::shared_ptr<const BITContent> Catalog::bit_content(uint16_t onid, const CatalogTable &t) {
  auto b = std::make_shared<BITContent>();
  size_t wire = 0;
  for (const auto &[n, part] : t.published) {
    (void)n;
    wire += part->wire.size();
  }
  b->lease = budget_->reserve(sizeof(BITContent) + wire * 256 + 16384);
  b->view.original_network_id = onid;
  b->view.version = t.version;
  for (auto &[n, part] : t.published) {
    (void)n;
    b->sections.push_back(part);
    const auto &p = part->get<TSBITParsedSection>();
    b->view.broadcast_view_propriety |= p.broadcast_view_propriety;
    for (const auto &d : p.network_descriptors)
      b->network.push_back(descriptor_view(d));
    for (const auto &v : p.broadcasters) {
      b->descriptors.emplace_back();
      for (const auto &d : v.descriptors)
        b->descriptors.back().push_back(descriptor_view(d));
      KirinoBroadcastBroadcasterView out{};
      out.broadcaster_id = v.broadcaster_id;
      out.has_name = v.name.has_value();
      if (v.name)
        out.name = analysis::text_view(*v.name);
      out.descriptors = b->descriptors.back().data();
      out.descriptor_count = b->descriptors.back().size();
      b->services.emplace_back();
      for (auto &entry : v.services)
        b->services.back().push_back({entry.service_id, entry.service_type});
      out.services = b->services.back().data();
      out.service_count = b->services.back().size();
      b->terrestrial.emplace_back();
      for (auto &d : v.terrestrial_descriptors) {
        KirinoBroadcastTerrestrialView item{};
        item.descriptor_ordinal = d.descriptor_ordinal;
        item.broadcaster_type = d.broadcaster_type;
        item.layout_decoded = d.layout_decoded;
        item.has_terrestrial_id = d.terrestrial_broadcaster_id.has_value();
        item.terrestrial_id = d.terrestrial_broadcaster_id.value_or(0);
        item.affiliation_ids = d.affiliation_ids.data();
        item.affiliation_count = d.affiliation_ids.size();
        b->affiliations.emplace_back();
        for (auto &affiliation : d.affiliation_broadcasters)
          b->affiliations.back().push_back(
              {affiliation.original_network_id, affiliation.broadcaster_id});
        item.broadcasters = b->affiliations.back().data();
        item.broadcaster_count = b->affiliations.back().size();
        item.private_bytes = reinterpret_cast<const uint8_t *>(d.private_bytes.data());
        item.private_size = d.private_bytes.size();
        b->terrestrial.back().push_back(item);
      }
      out.terrestrial = b->terrestrial.back().data();
      out.terrestrial_count = b->terrestrial.back().size();
      out.issues = v.issue_flags;
      b->broadcasters.push_back(out);
    }
  }
  b->view.broadcasters = b->broadcasters.data();
  b->view.broadcaster_count = b->broadcasters.size();
  b->view.network_descriptors = b->network.data();
  b->view.network_descriptor_count = b->network.size();
  b->lease->commit_metadata(sizeof(BITContent) + 64 + heap(*b));
  return b;
}

void Catalog::publish() {
  if (!dirty_ && evaluated_revision_ == state_revision)
    return;
  if (dirty_) {
    auto next = std::make_shared<CatalogContent>();
    next->lease = budget_->reserve(sizeof(CatalogContent) + limits_.max_services * 1024);
    size_t component_count = 0;
    for (const auto &[service, pid] : routes_) {
      next->pids.push_back(pid);
      next->pmt_pids.push_back(pid);
      auto it = tables_.find({pid, 2, service});
      if (it == tables_.end() || it->second.published.empty())
        continue;
      auto old = content->service_index.find(service);
      const auto &t = it->second;
      std::shared_ptr<const ServiceContent> node;
      if (old != content->service_index.end() &&
          old->second->sections.front() == t.published.begin()->second &&
          old->second->view.has_original_network_id == onids_.contains(service) &&
          (!onids_.contains(service) ||
           old->second->view.original_network_id == onids_.at(service)))
        node = old->second;
      else
        node = service_content(service, t);
      if (node->components.size() > limits_.max_components - component_count)
        throw api::Error{KIRINO_LIMIT};
      component_count += node->components.size();
      next->service_index.emplace(service, node);
      next->services.push_back(node->view);
      for (const auto &c : node->components)
        next->pids.push_back(c.pid);
    }
    next->component_count = component_count;
    for (const auto &[key, t] : tables_) {
      if (std::get<1>(key) != 0xc4 || t.published.empty())
        continue;
      const auto onid = std::get<2>(key);
      auto old = content->bit_index.find(onid);
      auto node = old != content->bit_index.end() &&
                          old->second->sections.front() == t.published.begin()->second
                      ? old->second
                      : bit_content(onid, t);
      next->bit_index.emplace(onid, node);
      next->bits.push_back(node->view);
    }
    next->lease->commit_metadata(sizeof(CatalogContent) + 64 + heap(next->services) +
                                 heap(next->bits) + heap(next->pids) + heap(next->pmt_pids) +
                                 (next->service_index.size() + next->bit_index.size()) * 128);
    content = std::move(next);
    ++revision;
    dirty_ = false;
    analysis::count_work(analysis::Work::collection_build);
    analysis::count_work(analysis::Work::index_build,
                         content->service_index.size() + content->bit_index.size());
  }
  KirinoAcquisitionItem next{};
  if (!(request_.mask & KIRINO_BROADCAST_CATALOG))
    next = {};
  else if (pat_complete_) {
    bool complete = true, has_components = false;
    if (tsid_) {
      auto pat = tables_.find({0, 0, *tsid_});
      complete = pat != tables_.end() && pat->second.pending.empty() && !pat->second.invalid;
    }
    for (const auto &[id, pid] : routes_) {
      auto t = tables_.find({pid, 2, id});
      if (t == tables_.end() || t->second.published.empty() || !t->second.pending.empty() ||
          t->second.invalid)
        complete = false;
      auto service = content->service_index.find(id);
      if (service != content->service_index.end()) {
        has_components |= !service->second->components.empty();
        if (!service->second->view.has_original_network_id)
          complete = false;
        else {
          auto bit = tables_.find({0x24, 0xc4, service->second->view.original_network_id});
          if (bit == tables_.end() || bit->second.published.empty() ||
              !bit->second.pending.empty() || bit->second.invalid)
            complete = false;
        }
      }
    }
    next = {complete ? (has_components ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_ABSENT)
                     : KIRINO_ACQUISITION_PARTIAL,
            complete ? 0u : KIRINO_ACQUISITION_REASON_INCOMPLETE};
  }
  if (lost_ && (request_.mask & KIRINO_BROADCAST_CATALOG)) {
    if (next.state == KIRINO_ACQUISITION_AVAILABLE || next.state == KIRINO_ACQUISITION_ABSENT) {
      lost_ = false;
      lost_reasons_ = 0;
    } else
      next = {KIRINO_ACQUISITION_STALE, lost_reasons_ | KIRINO_ACQUISITION_REASON_INCOMPLETE};
  }
  if (next.state != state.state || next.reasons != state.reasons) {
    state = next;
    ++state_revision;
  }
  evaluated_revision_ = state_revision;
}

void Catalog::gap(uint32_t reasons) {
  lost_ = true;
  lost_reasons_ |= reasons;
  for (auto &[key, table] : tables_) {
    (void)key;
    table.pending.clear();
    table.invalid = true;
    table.reobserved.clear();
  }
  state = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_INCOMPLETE};
  ++state_revision;
}
} // namespace kirino::broadcast
