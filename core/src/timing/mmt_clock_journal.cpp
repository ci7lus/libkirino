// SPDX-License-Identifier: MPL-2.0
#include "mmt_clock_journal.hpp"
#include "input/input_internal.hpp"
#include "mmt/association.hpp"
#include "mmt/provider_context.hpp"
#include <cstring>
#include <span>

namespace kirino::timing {
namespace {
// A mapping exists per asset and MPU. MPT repeats the timestamps of about 30
// upcoming audio MPUs per asset, and playback reads about 3 s ahead, so the
// MPU of the displayed picture needs room beyond those repeated entries.
constexpr size_t mapping_limit = 256, program_limit = 64, entry_bytes = 60 * 1024;

uint64_t be64(const uint8_t *p) {
  uint64_t n = 0;
  for (unsigned i = 0; i < 8; ++i)
    n = (n << 8) | p[i];
  return n;
}

bool same(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

bool utc(mmt::SourcePoint p, int32_t era, int64_t &out) {
  if (!p.timescale || (era != 0 && era != 1))
    return false;
  const auto seconds =
      int64_t(p.ntp >> 32) + int64_t(era) * (INT64_C(1) << 32) - INT64_C(2208988800);
  int64_t ticks = 0;
  return time::rescale_to_microseconds(p.ticks, {1, p.timescale}, ticks) &&
         checked_add(seconds * INT64_C(1000000),
                     int64_t((uint64_t(uint32_t(p.ntp)) * 1000000) >> 32), out) &&
         checked_add(out, ticks, out);
}

bool clock_accuracy(int precision, int64_t &out) noexcept {
  if (precision >= 0) {
    if (precision >= 63 || (UINT64_C(1) << precision) > uint64_t(INT64_MAX / 1000000))
      return false;
    out = int64_t(UINT64_C(1) << precision) * 1000000;
  } else {
    const auto exponent = unsigned(-precision);
    if (exponent >= 64)
      out = 1;
    else {
      const auto denominator = UINT64_C(1) << exponent;
      out = int64_t(UINT64_C(1000000) / denominator + (UINT64_C(1000000) % denominator != 0));
    }
  }
  return out <= (INT64_MAX - 1) / 2;
}

MMTClockReceipt receipt(const mmt::NtpObservation &n) {
  MMTClockReceipt out{};
  out.flow = n.flow;
  out.offset = n.observed_offset;
  out.ntp = be64(n.header.data() + 40);
  out.precision = int8_t(n.header[3]);
  out.leap = n.header[0] >> 6;
  out.era = (out.ntp >> 63) ? 0 : 1;
  const auto &f = n.flow;
  constexpr std::array<uint8_t, 16> destination{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1};
  out.qualified = ((n.header[0] >> 3) & 7) == 4 && (n.header[0] & 7) == 5 && out.leap != 3 &&
                  f.ip_version == 6 && f.destination_port == 123 && f.destination == destination &&
                  utc({out.ntp, 0, 1}, out.era, out.utc) &&
                  clock_accuracy(out.precision, out.uncertainty_us);
  return out;
}

size_t event_bytes(const std::optional<mmt::Event> &event) {
  if (!event)
    return 0;
  const auto &e = *event;
  size_t n = sizeof(e) + 1024 + e.language.size() + e.title.bytes.size() +
             e.description.bytes.size() + e.extended_description.bytes.size();
  for (const auto &item : e.extended_items)
    n += sizeof(item) + sizeof(KirinoSIMMTExtendedItemView) + 256 + item.description.bytes.size() +
         item.value.bytes.size();
  return n + e.genres.size() * (sizeof(e.genres[0]) + sizeof(KirinoSIGenreView));
}

KirinoSITextView text(const mmt::Text &v) {
  return {reinterpret_cast<const uint8_t *>(v.bytes.data()),
          v.bytes.size(),
          v.invalid_count ? nullptr : v.bytes.data(),
          v.invalid_count ? 0 : v.bytes.size(),
          !v.invalid_count,
          v.invalid_count,
          KIRINO_SI_TEXT_UTF8};
}

void views(MMTPFPublication &p) {
  for (size_t i = 0; i < 2; ++i) {
    const auto &event = i ? p.following : p.present;
    if (!event)
      continue;
    const auto &e = *event;
    auto &v = p.views[i];
    const auto &s = p.subject;
    v.source = {KIRINO_TRANSPORT_MMT,
                s.source.table_id,
                {.mmt = {mmt::context_view(s.source.context), s.source.packet_id}}};
    v.subject = {KIRINO_TRANSPORT_MMT,
                 {.mmt = {mmt::context_view(s.source.context), s.source.original_network_id,
                          s.source.tlv_stream_id, s.service_id}},
                 true};
    v.association = {p.association, p.service};
    v.event_id = e.id;
    v.following = i == 1;
    if (e.start_unix_ms)
      v.start_time = {*e.start_unix_ms, 1000, 0, true};
    if (e.duration_seconds)
      v.duration = {*e.duration_seconds, 1, 0, true};
    v.running_status = e.running_status;
    v.free_ca_mode = e.free_ca_mode;
    v.version = p.version;
    v.observed_offset = p.offset;
    v.state = KIRINO_SI_COMPLETE;
    auto &d = v.details.mmt;
    d.language = {reinterpret_cast<const uint8_t *>(e.language.data()), e.language.size()};
    d.title = text(e.title);
    d.description = text(e.description);
    d.extended_description = text(e.extended_description);
    p.items[i].reserve(e.extended_items.size());
    for (const auto &item : e.extended_items)
      p.items[i].push_back({text(item.description), text(item.value)});
    d.extended_items = p.items[i].data();
    d.extended_item_count = p.items[i].size();
    p.genres[i].reserve(e.genres.size());
    for (const auto &g : e.genres)
      p.genres[i].push_back({g[0], g[1], g[2], g[3]});
    v.genres = p.genres[i].data();
    v.genre_count = p.genres[i].size();
    d.raw_descriptors = d.fragment_structure = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
  }
}

ClockReservation reserve(const ClockAllocator &budget, size_t n, bool handle = false) {
  if (n > entry_bytes)
    throw analysis::Limit{};
  return reserve_clock(budget, {0, n, n, handle ? 1u : 0u});
}

// History and snapshot copies grow with the mapping count; only the shared
// budget bounds them.
ClockReservation reserve_copy(const ClockAllocator &budget, size_t n, bool handle = false) {
  return reserve_clock(budget, {0, n, n, handle ? 1u : 0u});
}

std::shared_ptr<MMTClockRoot> copy_mapping(const MMTClockRoot &old, ClockReservation allocation) {
  auto record = std::make_shared<MMTClockRoot>();
  record->reservation = std::move(allocation);
  record->context = old.context;
  record->flow = old.flow;
  record->package = old.package;
  record->asset = old.asset;
  record->service = old.service;
  record->packet = old.packet;
  record->source_packet = old.source_packet;
  record->route_generation = old.route_generation;
  record->serial = old.serial;
  record->version = old.version;
  record->receipt = old.receipt;
  record->timescale = old.timescale;
  record->has_timestamp = old.has_timestamp;
  record->has_extended = old.has_extended;
  record->timestamp_receipt = old.timestamp_receipt;
  record->extended_receipt = old.extended_receipt;
  record->timestamp = old.timestamp;
  record->extended = old.extended;
  record->supporting_receipts = old.supporting_receipts;
  return record;
}

const mmt::Inventory::Service *eligible(const mmt::Information &root,
                                        const mmt::TrackConfiguration &track) {
  if (!root.inventory)
    return nullptr;
  const auto &key = track.data.transport.service;
  const auto generation = mmt::route_generation(&root, key.context);
  for (const auto &s : root.inventory->services)
    if (s.mpt_acquired && s.id.value == track.data.description.service.value &&
        s.transport == key &&
        (s.mpt_route_generation == generation || (!s.mpt_route_generation && generation == 1)) &&
        s.mpt_source_packet)
      return &s;
  return nullptr;
}

const mmt::UdpFlow *flow(const mmt::Information &root, const mmt::ContextKey &context) {
  for (const auto &f : root.flows)
    if (f->context == context)
      return &f->flow;
  return nullptr;
}
} // namespace

std::unique_ptr<MMTClockJournal> MMTClockJournal::create(std::shared_ptr<analysis::Budget> budget,
                                                         KirinoObservationID observation) {
  auto allocation =
      reserve(budget, sizeof(MMTClockJournal) + clock_allocation_overhead +
                          mapping_limit * sizeof(Mapping) + program_limit * sizeof(programs_[0]));
  return std::unique_ptr<MMTClockJournal>(
      new MMTClockJournal(std::move(budget), observation, std::move(allocation)));
}

MMTClockJournal::MMTClockJournal(std::shared_ptr<analysis::Budget> budget,
                                 KirinoObservationID observation, ClockReservation allocation)
    : budget_(std::move(budget)), reservation_(std::move(allocation)) {
  mappings_.reserve(mapping_limit);
  programs_.reserve(program_limit);
  reset(observation);
}

void MMTClockJournal::reset(KirinoObservationID observation) {
  auto allocation =
      reserve(budget_, sizeof(KirinoClockJournalIdentity) + clock_allocation_overhead);
  auto identity = std::make_shared<KirinoClockJournalIdentity>();
  identity->reservation = std::move(allocation);
  mappings_.clear();
  programs_.clear();
  ntp_count_ = 0;
  ntp_evicted_through_ = 0;
  calendar_.reset();
  checked_calendar_.reset();
  observation_ = observation;
  identity_ = std::move(identity);
  serial_ = gap_serial_ = 0;
  limited_ = conflicting_ = mapping_limited_ = binding_limited_ = false;
  missed_through_.reset();
  evicted_count_ = 0;
  eviction_overflow_ = calendar_domain_unresolved_ = false;
  ++revision_;
}

bool MMTClockJournal::evict() noexcept {
  const auto discard =
      std::find_if(mappings_.begin(), mappings_.end(), [](const auto &m) { return !m.conflict; });
  if (discard != mappings_.end()) {
    mappings_.erase(discard);
    return true;
  }
  if (!mappings_.empty()) {
    mapping_limited_ = true;
    return false;
  }
  if (!programs_.empty()) {
    drop_program();
    return true;
  }
  return false;
}

void MMTClockJournal::drop_program() noexcept {
  const auto service = programs_.front()->service;
  const bool known = std::any_of(
      evicted_services_.begin(), evicted_services_.begin() + evicted_count_, [&](auto old) {
        return old.source.value == service.source.value && old.value == service.value;
      });
  if (!service.value || (!known && evicted_count_ == evicted_services_.size()))
    eviction_overflow_ = true;
  else if (!known)
    evicted_services_[evicted_count_++] = service;
  programs_.erase(programs_.begin());
}

void MMTClockJournal::published(const mmt::Information &root) noexcept {
  if (!same(root.observation, observation_))
    return;
  const auto missed = [&] {
    uint64_t offset = missed_through_.value_or(0);
    for (const auto &p : root.programs)
      offset =
          std::max(offset, std::max(p->present->observed_offset, p->following->observed_offset));
    for (const auto &n : root.ntp)
      offset = std::max(offset, n->observed_offset);
    for (const auto &m : root.mpt_evidence)
      offset = std::max(offset, m->input_range.end);
    for (const auto &f : root.flows)
      offset = std::max(offset, f->observed_offset);
    missed_through_ = offset;
    limited_ = true;
    ++gap_serial_;
  };
  try {
    collect(root);
    limited_ = false;
  } catch (const analysis::Limit &) {
    missed();
  } catch (const std::bad_alloc &) {
    missed();
  } catch (...) {
    missed();
  }
  ++revision_;
}

void MMTClockJournal::collect(const mmt::Information &root) {
  for (const auto &n : root.ntp) {
    auto value = receipt(*n);
    value.gap_serial = gap_serial_;
    if (std::any_of(ntp_.begin(), ntp_.begin() + ntp_count_, [&](const auto &old) {
          return old.offset == value.offset && old.flow == value.flow;
        }))
      continue;
    if (ntp_count_ == ntp_.size()) {
      ntp_evicted_through_ = std::max(ntp_evicted_through_, ntp_[0].offset);
      std::move(ntp_.begin() + 1, ntp_.end(), ntp_.begin());
      --ntp_count_;
    }
    if (value.qualified)
      for (size_t i = 0; i < ntp_count_; ++i) {
        const auto &old = ntp_[i];
        const auto old_seconds = (old.ntp >> 32) + (uint64_t(old.era) << 32);
        const auto next_seconds = (value.ntp >> 32) + (uint64_t(value.era) << 32);
        const bool backwards =
            old_seconds > next_seconds ||
            (old_seconds == next_seconds && uint32_t(old.ntp) > uint32_t(value.ntp));
        if (old.qualified && (old.flow != value.flow || (old.offset < value.offset && backwards)))
          conflicting_ = true;
      }
    ntp_[ntp_count_++] = value;
    if (calendar_ && !calendar_->after && calendar_->before) {
      if (value.qualified && value.leap == calendar_->before->leap)
        calendar_->after = value;
      else
        calendar_->before.reset();
    }
    for (auto &old : programs_)
      if (!old->after && old->before) {
        auto allocation =
            reserve(budget_, sizeof(MMTPFPublication) + 1024 + event_bytes(old->present) +
                                 event_bytes(old->following));
        auto copy = std::make_shared<MMTPFPublication>();
        copy->subject = old->subject;
        copy->service = old->service;
        copy->association = old->association;
        copy->version = old->version;
        copy->offset = old->offset;
        copy->route_generation = old->route_generation;
        copy->gap_serial = old->gap_serial;
        copy->present = old->present;
        copy->following = old->following;
        copy->before = old->before;
        if (value.qualified && value.leap == old->before->leap)
          copy->after = value;
        else
          copy->before.reset();
        copy->reservation = std::move(allocation);
        views(*copy);
        old = std::move(copy);
      }
  }
  calendar_domain_unresolved_ = root.time_tables.size() > 1;
  for (const auto &t : root.time_tables)
    if (!calendar_ || t->observed_offset > calendar_->offset) {
      if (calendar_ && calendar_->after)
        checked_calendar_ = calendar_;
      calendar_ = MMTCalendarReceipt{t->observed_offset, t->unix_ms, {}, {}};
      if (ntp_count_ && ntp_[ntp_count_ - 1].qualified)
        calendar_->before = ntp_[ntp_count_ - 1];
    }
  const auto authority = [&](const mmt::ContextKey &context, const std::vector<uint8_t> &package,
                             KirinoServiceID id, uint16_t source_packet, uint64_t generation) {
    return root.inventory &&
           std::any_of(root.inventory->services.begin(), root.inventory->services.end(),
                       [&](const auto &service) {
                         return service.id.value == id.value &&
                                service.transport.context == context &&
                                service.transport.package == package && service.mpt_acquired &&
                                service.mpt_source_packet == source_packet &&
                                (service.mpt_route_generation == generation ||
                                 (!service.mpt_route_generation && generation == 1));
                       });
  };
  const auto member = [&](const mmt::ContextKey &context, const std::vector<uint8_t> &package,
                          KirinoServiceID id) {
    if (!root.inventory)
      return static_cast<const mmt::Inventory::Service *>(nullptr);
    const auto found = std::find_if(
        root.inventory->services.begin(), root.inventory->services.end(), [&](const auto &service) {
          return service.id.value == id.value && service.transport.context == context &&
                 service.transport.package == package;
        });
    return found == root.inventory->services.end() ? nullptr : &*found;
  };
  const auto publish =
      [&](std::shared_ptr<MMTClockRoot> record) -> std::shared_ptr<const KirinoClockEvidence> {
    if (!record->route_generation || !record->has_timestamp || !record->has_extended ||
        !record->timescale || !record->extended.uniform_pts_offsets)
      return {};
    auto evidence = std::make_shared<KirinoClockEvidence>();
    evidence->budget = budget_;
    evidence->source = record;
    evidence->journal = identity_;
    evidence->retained_serial = record->serial;
    auto &p = evidence->point;
    p.kind = KIRINO_TRANSPORT_MMT;
    p.observation = observation_;
    p.service = record->service;
    p.interval_id = record->serial;
    p.physical_offset = record->receipt.begin;
    if (root.inventory)
      for (const auto &track : root.inventory->tracks)
        if (track->data.transport.service.context == record->context &&
            track->data.transport.service.package == record->package &&
            track->data.transport.asset == record->asset &&
            track->data.packet_id == record->packet) {
          p.track = track->data.description.track;
          p.value.mmt.configuration_revision = track->data.description.revision;
        }
    p.value.mmt.track = {KIRINO_TRANSPORT_MMT,
                         {.mmt = {mmt::context_view(record->context),
                                  {record->package.data(), record->package.size()},
                                  {record->asset.data(), record->asset.size()},
                                  record->packet}}};
    p.value.mmt.pts = {record->timestamp.ntp, 0, record->timescale};
    p.value.mmt.dts = p.value.mmt.pts;
    const auto receipt_view = [](const mmt::MappingReceipt &r) -> KirinoMMTMappingReceiptView {
      return {{r.range.begin, r.range.end}, r.source_packet_id, r.table_version};
    };
    record->supporting_receipts = {receipt_view(record->timestamp_receipt),
                                   receipt_view(record->extended_receipt)};
    p.value.mmt.supporting_receipts = &record->supporting_receipts;
    p.value.mmt.mpu_sequence = record->timestamp.sequence;
    p.state = KIRINO_PROJECTION_UNKNOWN;
    p.reason = KIRINO_PROJECTION_NO_EVIDENCE;
    return evidence;
  };
  for (auto it = mappings_.begin(); it != mappings_.end();) {
    const auto &old = *it->source;
    const auto generation = mmt::route_generation(&root, old.context);
    const auto membership = member(old.context, old.package, old.service);
    if ((it->membership_confirmed && !membership) ||
        (membership && membership->mpt_source_packet &&
         membership->mpt_source_packet != old.source_packet) ||
        (old.route_generation && old.route_generation != generation) ||
        (!old.route_generation && generation > 1) ||
        (generation &&
         !authority(old.context, old.package, old.service, old.source_packet, generation))) {
      it = mappings_.erase(it);
      continue;
    }
    if (membership)
      it->membership_confirmed = true;
    if (!old.route_generation && generation == 1) {
      auto record =
          copy_mapping(old, reserve(budget_, sizeof(MMTClockRoot) + sizeof(KirinoClockEvidence) +
                                                 1024 + old.package.size() + old.asset.size() +
                                                 (old.extended.dts_pts_offsets.size() +
                                                  old.extended.pts_offsets.size()) *
                                                     sizeof(uint16_t)));
      record->flow = *flow(root, old.context);
      record->route_generation = 1;
      auto evidence = publish(record);
      record->evidence = evidence;
      it->source = std::move(record);
      it->evidence = std::move(evidence);
    }
    ++it;
  }
  if (!mapping_limited_)
    for (const auto &m : root.mpt_evidence)
      for (const auto &asset : m->assets) {
        const auto generation = mmt::route_generation(&root, m->service.context);
        if (m->route_generation != generation && (m->route_generation || generation != 1))
          continue;
        const auto ingest = [&](uint32_t sequence, const mmt::MpuTimestamp *basic,
                                const mmt::MpuExtendedTimestamp *extended) {
          const auto membership = member(m->service.context, m->service.package, m->id);
          if (membership && membership->mpt_source_packet &&
              membership->mpt_source_packet != m->source_packet_id)
            return;
          if (generation && !authority(m->service.context, m->service.package, m->id,
                                       m->source_packet_id, generation))
            return;
          auto old = std::find_if(mappings_.begin(), mappings_.end(), [&](const auto &entry) {
            const auto &r = *entry.source;
            return r.context == m->service.context && r.package == m->service.package &&
                   r.asset == asset.asset && r.packet == asset.packet_id &&
                   r.source_packet == m->source_packet_id && r.route_generation == generation &&
                   r.timestamp.sequence == sequence;
          });
          if (old != mappings_.end()) {
            const auto &r = *old->source;
            const bool conflict = (basic && r.has_timestamp && r.timestamp != *basic) ||
                                  (extended && r.has_extended && r.extended != *extended) ||
                                  (asset.declared_timescale && r.timescale &&
                                   r.timescale != *asset.declared_timescale);
            old->conflict |= conflict;
            if (old->conflict)
              return;
            if ((!basic || r.has_timestamp) && (!extended || r.has_extended) &&
                (!asset.declared_timescale || r.timescale)) {
              if (m->input_range.end > old->confirmed) {
                old->confirmed = m->input_range.end;
                std::rotate(old, old + 1, mappings_.end());
              }
              return;
            }
          }
          const auto extra =
              extended ? (extended->dts_pts_offsets.size() + extended->pts_offsets.size()) *
                             sizeof(uint16_t)
              : old != mappings_.end() ? (old->source->extended.dts_pts_offsets.size() +
                                          old->source->extended.pts_offsets.size()) *
                                             sizeof(uint16_t)
                                       : 0;
          auto allocation =
              reserve(budget_, sizeof(MMTClockRoot) + sizeof(KirinoClockEvidence) + 1024 +
                                   m->service.package.size() + asset.asset.size() + extra);
          std::shared_ptr<MMTClockRoot> record;
          if (old == mappings_.end()) {
            record = std::make_shared<MMTClockRoot>();
            record->reservation = std::move(allocation);
          } else {
            record = copy_mapping(*old->source, std::move(allocation));
          }
          record->context = m->service.context;
          if (generation)
            record->flow = *flow(root, m->service.context);
          record->package = m->service.package;
          record->asset = asset.asset;
          record->service = m->id;
          record->packet = asset.packet_id;
          record->source_packet = m->source_packet_id;
          record->route_generation = generation;
          record->version = m->version;
          record->receipt = m->input_range;
          if (asset.declared_timescale)
            record->timescale = *asset.declared_timescale;
          record->timestamp.sequence = sequence;
          const mmt::MappingReceipt receipt{m->input_range, m->source_packet_id, m->version};
          if (basic && !record->has_timestamp) {
            record->timestamp = *basic;
            record->timestamp_receipt = receipt;
            record->has_timestamp = true;
          }
          if (extended && !record->has_extended) {
            record->extended = *extended;
            record->extended_receipt = receipt;
            record->has_extended = true;
          }
          if (serial_ == UINT64_MAX)
            throw analysis::Limit{};
          record->serial = ++serial_;
          auto evidence = publish(record);
          record->evidence = evidence;
          if (old != mappings_.end())
            mappings_.erase(old);
          while (mappings_.size() >= mapping_limit)
            if (!evict())
              throw analysis::Limit{};
          mappings_.push_back({std::move(record), std::move(evidence), m->input_range.end, false,
                               membership != nullptr});
        };
        for (const auto &timestamp : asset.timestamps) {
          const auto extended =
              std::find_if(asset.extended_timestamps.begin(), asset.extended_timestamps.end(),
                           [&](const auto &e) { return e.sequence == timestamp.sequence; });
          ingest(timestamp.sequence, &timestamp,
                 extended == asset.extended_timestamps.end() ? nullptr : &*extended);
        }
        for (const auto &extended : asset.extended_timestamps)
          if (std::none_of(asset.timestamps.begin(), asset.timestamps.end(),
                           [&](const auto &t) { return t.sequence == extended.sequence; }))
            ingest(extended.sequence, nullptr, &extended);
      }
  for (const auto &program : root.programs)
    for (const auto &receipt : root.scope_receipts)
      if (receipt.subject == program->subject && receipt.version == program->version &&
          (receipt.section_mask & 3) == 3 &&
          receipt.route_generation == mmt::route_generation(&root, program->subject.source.context))
        collect_program(root, *program, receipt);
}

void MMTClockJournal::collect_program(const mmt::Information &root,
                                      const mmt::PresentFollowing &program,
                                      const mmt::ScopeReceipt &receipt) {
  const auto source_receipt_offset = receipt.observed_offset;
  if (missed_through_ && source_receipt_offset <= *missed_through_)
    return;
  if (std::any_of(programs_.begin(), programs_.end(), [&](const auto &old) {
        return old->subject == program.subject && old->version == program.version &&
               old->offset == source_receipt_offset;
      }))
    return;
  const auto association =
      mmt::associate(root, program.subject.source, program.subject.service_id, program.version, 3);
  const size_t bytes = sizeof(MMTPFPublication) + 1024 + event_bytes(program.present->event) +
                       event_bytes(program.following->event);
  while (programs_.size() >= program_limit)
    drop_program();
  auto allocation = reserve(budget_, bytes);
  auto copy = std::make_shared<MMTPFPublication>();
  copy->reservation = std::move(allocation);
  copy->subject = program.subject;
  copy->version = program.version;
  copy->offset = source_receipt_offset;
  copy->route_generation = mmt::route_generation(&root, program.subject.source.context);
  copy->gap_serial = gap_serial_;
  copy->association = association.state;
  copy->service = association.service;
  copy->present = program.present->event;
  copy->following = program.following->event;
  const auto *ntp_before_complete_publication = ntp_count_ ? &ntp_[ntp_count_ - 1] : nullptr;
  if (ntp_before_complete_publication && ntp_before_complete_publication->qualified)
    copy->before = *ntp_before_complete_publication;
  views(*copy);
  programs_.push_back(std::move(copy));
}

std::optional<MMTClockReceipt> MMTClockJournal::application_clock(uint64_t offset) const noexcept {
  for (size_t i = 0; i < ntp_count_; ++i)
    if (ntp_[i].offset == offset)
      return ntp_[i];
  return {};
}

void MMTClockJournal::program_received(const mmt::Information &root,
                                       const mmt::ScopeReceipt &receipt) noexcept {
  if (!same(root.observation, observation_))
    return;
  try {
    for (const auto &program : root.programs)
      if (program->subject == receipt.subject && program->version == receipt.version &&
          (receipt.section_mask & 3) == 3 &&
          receipt.route_generation == mmt::route_generation(&root, receipt.subject.source.context))
        collect_program(root, *program, receipt);
    limited_ = false;
  } catch (...) {
    missed_through_ = std::max(missed_through_.value_or(0), receipt.observed_offset);
    limited_ = true;
    ++gap_serial_;
  }
  ++revision_;
}

std::shared_ptr<const MMTClockHistory> MMTClockJournal::history() {
  auto allocation = reserve_copy(
      budget_,
      sizeof(MMTClockHistory) + 1024 +
          mappings_.size() * (sizeof(Mapping) + sizeof(std::shared_ptr<const MMTClockRoot>)) +
          programs_.size() * sizeof(programs_[0]) + ntp_count_ * sizeof(MMTClockReceipt) +
          evicted_count_ * sizeof(KirinoServiceID));
  auto out = std::make_shared<MMTClockHistory>();
  out->reservation = std::move(allocation);
  out->mappings.reserve(mappings_.size());
  out->points.reserve(mappings_.size());
  out->conflicts.reserve(mappings_.size());
  for (const auto &entry : mappings_) {
    if (entry.conflict)
      out->conflicts.push_back(entry.source);
    if (entry.evidence) {
      out->mappings.push_back(entry.source);
      out->points.push_back(entry.evidence);
    }
  }
  out->programs.assign(programs_.begin(), programs_.end());
  out->ntp.assign(ntp_.begin(), ntp_.begin() + ntp_count_);
  out->evicted_services.assign(evicted_services_.begin(),
                               evicted_services_.begin() + evicted_count_);
  out->eviction_overflow = eviction_overflow_;
  out->calendar_domain_unresolved = calendar_domain_unresolved_;
  out->calendar = applied_calendar();
  out->gap_serial = gap_serial_;
  out->ntp_evicted_through = ntp_evicted_through_;
  out->limited = limited_ || mapping_limited_ || binding_limited_;
  out->conflicting = conflicting_;
  return out;
}

KirinoClockSnapshot *MMTClockJournal::snapshot(KirinoAcquisitionItem acquisition,
                                               const KirinoRecordingOriginView &recording_origin,
                                               std::shared_ptr<const void> recording_origin_owner) {
  auto h = history();
  const auto bytes =
      sizeof(KirinoClockSnapshot) + 1024 + h->ntp.size() * sizeof(KirinoClockAnchorView) +
      h->mappings.size() * (sizeof(KirinoClockIntervalView) + sizeof(KirinoClockPointView) +
                            sizeof(std::shared_ptr<const KirinoClockEvidence>));
  auto allocation = reserve_copy(budget_, bytes, true);
  auto out = std::make_unique<KirinoClockSnapshot>();
  out->reservation = std::move(allocation);
  out->budget = budget_;
  out->mmt_history = h;
  out->recording_origin_owner = std::move(recording_origin_owner);
  out->intervals.reserve(h->mappings.size());
  out->points.reserve(h->points.size());
  out->evidence = h->points;
  for (size_t i = 0; i < h->mappings.size(); ++i) {
    const auto &r = *h->mappings[i];
    KirinoClockIntervalView v{};
    v.id = r.serial;
    v.observation = observation_;
    v.service = r.service;
    v.kind = KIRINO_TRANSPORT_MMT;
    auto &m = v.value.mmt;
    m.service = {KIRINO_TRANSPORT_MMT,
                 {.mmt = {mmt::context_view(r.context), {r.package.data(), r.package.size()}}}};
    m.route_generation = r.route_generation;
    m.begin = m.end = {r.timestamp.ntp, 0, r.timescale};
    m.first_evidence_offset = r.receipt.begin;
    m.last_evidence_offset = r.receipt.end;
    out->intervals.push_back(v);
    out->points.push_back(h->points[i]->point);
  }
  out->anchors.reserve(h->ntp.size());
  for (const auto &n : h->ntp) {
    KirinoClockAnchorView anchor{};
    anchor.kind = KIRINO_TRANSPORT_MMT;
    anchor.observed_offset = n.offset;
    auto &m = anchor.value.mmt;
    m.source = {n.ntp, 0, 1};
    m.flow = mmt::network_flow(n.flow);
    m.precision_log2 = n.precision;
    m.ntp_observed_offset = n.offset;
    m.has_era = n.qualified;
    m.era = n.era;
    m.leap_indicator = n.leap;
    m.qualification = h->conflicting ? KIRINO_CLOCK_UTC_CONFLICTING
                      : n.qualified  ? KIRINO_CLOCK_UTC_QUALIFIED
                                     : KIRINO_CLOCK_UTC_UNKNOWN;
    if (n.qualified) {
      int64_t lower = 0, upper = 0;
      if (checked_sub(n.utc, n.uncertainty_us, lower) &&
          checked_add(n.utc, n.uncertainty_us, upper) && checked_add(upper, 1, upper)) {
        m.lower_utc = micros(lower);
        m.upper_utc = micros(upper);
      } else {
        m.qualification = KIRINO_CLOCK_UTC_UNKNOWN;
        m.has_era = false;
      }
    }
    out->anchors.push_back(anchor);
  }
  auto &v = out->view;
  v.anchors = out->anchors.data();
  v.anchor_count = out->anchors.size();
  v.observation = observation_;
  v.revision = revision_;
  v.acquisition = acquisition;
  if (limited_)
    v.acquisition = {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_LIMIT};
  v.recording_origin = recording_origin;
  v.intervals = out->intervals.data();
  v.interval_count = out->intervals.size();
  v.points = out->points.data();
  v.point_count = out->points.size();
  return out.release();
}

KirinoClockPublication *
MMTClockJournal::publication(const KirinoRecordingOriginView &recording_origin,
                             std::shared_ptr<const void> recording_origin_owner) {
  auto h = history();
  auto allocation =
      reserve(budget_, sizeof(KirinoClockPublication) + clock_allocation_overhead, true);
  auto out = std::make_unique<KirinoClockPublication>();
  out->reservation = std::move(allocation);
  out->budget = budget_;
  out->observation = observation_;
  out->revision = revision_;
  out->journal = identity_;
  out->mmt_history = std::move(h);
  out->first_serial = mappings_.empty() ? serial_ + 1 : mappings_.front().source->serial;
  out->last_serial = serial_;
  out->recording_origin = recording_origin;
  out->recording_origin_owner = std::move(recording_origin_owner);
  return out.release();
}

std::shared_ptr<const KirinoClockEvidence>
MMTClockJournal::bind(const mmt::SampleClockInput &sample, const mmt::Information &raw,
                      const mmt::Information &media, mmt::Budget budget) {
  const auto &h = sample.header;
  const auto &configuration = *sample.configuration;
  if (h.observation.source.value != observation_.source.value ||
      !same(raw.observation, observation_) || !same(media.observation, h.observation) ||
      h.corrupt || !h.source_timing || !h.mpu_sequence_number || !h.input_range || !h.pts.valid ||
      h.pts.epoch != h.epoch || !h.epoch ||
      configuration.data.description.revision != h.configuration_revision)
    return {};
  const auto &t = *h.source_timing;
  if (!t.timescale || !t.ordinal_qualified || !t.mpu_head || t.index_from_sample_number ||
      t.mpu_head->begin > h.input_range->begin || t.mpu_head->end > h.input_range->end)
    return {};
  const auto *r = eligible(raw, configuration), *m = eligible(media, configuration);
  const auto &key = configuration.data.transport;
  const auto *raw_flow = flow(raw, key.service.context),
             *media_flow = flow(media, key.service.context);
  if (!r || !m || !raw_flow || !media_flow || *raw_flow != *media_flow ||
      r->mpt_source_packet != m->mpt_source_packet)
    return {};
  if (t.declaration_limited) {
    binding_limit();
    return {};
  }
  if (mapping_limited_ || !t.declaration)
    return {};
  const auto &used = *t.declaration;
  if (used.route_generation != mmt::route_generation(&media, key.service.context) ||
      used.timestamp_receipt != t.timestamp_receipt ||
      used.extended_timestamp_receipt != t.extended_timestamp_receipt ||
      used.timestamp_receipt.source_packet_id != *m->mpt_source_packet ||
      used.extended_timestamp_receipt.source_packet_id != *m->mpt_source_packet ||
      used.value.timestamp.sequence != *h.mpu_sequence_number ||
      used.value.timestamp.ntp != t.ntp || used.value.timescale != t.timescale)
    return {};
  const auto &declared = used.value.extended;
  if (!declared.uniform_pts_offsets || declared.leap_indicator != t.leap_indicator ||
      t.access_unit_index >= declared.dts_pts_offsets.size() ||
      t.access_unit_index >= declared.pts_offsets.size() || declared.pts_offsets.empty())
    return {};
  const auto expected_dts = -int64_t(declared.decoding_time_offset) +
                            int64_t(t.access_unit_index) * declared.pts_offsets[0];
  if (expected_dts != t.dts_offset ||
      expected_dts + declared.dts_pts_offsets[t.access_unit_index] != t.pts_offset)
    return {};
  for (const auto *information : {&raw, &media})
    if (std::none_of(information->inventory->tracks.begin(), information->inventory->tracks.end(),
                     [&](const auto &track) {
                       return mmt::TrackConfiguration::equivalent(track->data, configuration.data);
                     }))
      return {};
  for (const auto &information : {&raw, &media})
    for (const auto &mpt : information->mpt_evidence) {
      if (mpt->service != key.service ||
          mpt->source_packet_id != used.timestamp_receipt.source_packet_id)
        continue;
      for (const auto &asset : mpt->assets) {
        if (asset.asset != key.asset || asset.packet_id != configuration.data.packet_id)
          continue;
        if (asset.declared_timescale && *asset.declared_timescale != used.value.timescale)
          return {};
        for (const auto &timestamp : asset.timestamps)
          if (timestamp.sequence == used.value.timestamp.sequence &&
              timestamp != used.value.timestamp)
            return {};
        for (const auto &timestamp : asset.extended_timestamps)
          if (timestamp.sequence == used.value.extended.sequence &&
              timestamp != used.value.extended)
            return {};
      }
    }
  std::shared_ptr<const MMTClockRoot> basic;
  for (const auto &entry : mappings_) {
    const auto &record = entry.source;
    if (record->context != key.service.context || record->package != key.service.package ||
        record->asset != key.asset || record->packet != configuration.data.packet_id ||
        record->source_packet != *r->mpt_source_packet || record->flow != *raw_flow ||
        record->route_generation != mmt::route_generation(&raw, key.service.context) ||
        record->timestamp.sequence != *h.mpu_sequence_number)
      continue;
    if (entry.conflict)
      return {};
    if (record->has_timestamp && record->has_extended &&
        record->timescale == used.value.timescale && record->timestamp == used.value.timestamp &&
        record->extended == used.value.extended)
      basic = record;
  }
  if (!basic)
    return {};
  auto canonical = basic->evidence.lock();
  if (!canonical)
    return {};
  int64_t begin = 0, length = 0, end = 0;
  if (!time::rescale_to_microseconds(h.pts.value, {1, uint32_t(h.pts.timescale)}, begin))
    return {};
  end = begin;
  if (h.duration.valid && h.duration.timescale > 0 &&
      time::rescale_to_microseconds(h.duration.value, {1, uint32_t(h.duration.timescale)},
                                    length) &&
      length > 0 && !checked_add(begin, length, end))
    return {};
  std::shared_ptr<const mmt::TrackConfiguration> expected;
  if (configuration.copy_for_index(budget, expected) != KIRINO_OK)
    return {};
  auto allocation = reserve(budget, sizeof(KirinoClockEvidence) + clock_allocation_overhead);
  auto out = std::make_shared<KirinoClockEvidence>();
  out->budget = budget;
  out->reservation = std::move(allocation);
  out->origin = canonical;
  out->source = basic;
  out->point = canonical->point;
  out->point.media_observation = h.observation;
  out->point.has_media_binding = true;
  out->point.media_configuration_revision = h.configuration_revision;
  out->point.state = KIRINO_PROJECTION_UNKNOWN;
  out->point.reason = KIRINO_PROJECTION_NO_UTC;
  out->point.track = h.track;
  out->point.physical_offset = h.input_range->begin;
  out->point.acquisition_sequence = h.decode_order;
  auto &p = out->point.value.mmt;
  p.pts = {t.ntp, t.pts_offset, t.timescale};
  p.dts = {t.ntp, t.dts_offset, t.timescale};
  p.input_range = {h.input_range->begin, h.input_range->end};
  const auto receipt_view = [](const mmt::MappingReceipt &r) -> KirinoMMTMappingReceiptView {
    return {{r.range.begin, r.range.end}, r.source_packet_id, r.table_version};
  };
  p.has_used_receipts = true;
  auto binding_allocation =
      reserve(budget, sizeof(MMTMediaClockBinding) + clock_allocation_overhead);
  auto binding = std::make_shared<MMTMediaClockBinding>();
  binding->reservation = std::move(binding_allocation);
  binding->configuration = std::move(expected);
  binding->used_receipts = {receipt_view(used.timestamp_receipt),
                            receipt_view(used.extended_timestamp_receipt)};
  p.used_receipts = &binding->used_receipts;
  out->mmt_binding = std::move(binding);
  p.mpu_head = {t.mpu_head->begin, t.mpu_head->end};
  p.ordinal_qualified = true;
  p.initial_media_head = t.initial_media_head;
  p.access_unit_index = t.access_unit_index;
  p.configuration_revision = h.configuration_revision;
  p.leap_indicator = t.leap_indicator;
  p.applied_leap_correction = t.applied_leap_correction;
  out->begin_us = begin;
  out->end_us = end;
  out->clock_offset_us = -begin;
  out->native_epoch = h.epoch;
  out->point.stamp = {out.get(), micros(begin), h.epoch, 0};
  out->point.stamp.time.epoch = h.epoch;
  binding_limited_ = false;
  return out;
}

namespace {
struct ProjectionState {
  bool limited, conflicting, calendar_domain_unresolved;
  std::span<const MMTClockReceipt> ntp;
  const std::optional<MMTCalendarReceipt> &calendar;
};

KirinoClockPointView project_with(const KirinoClockEvidence &e, const ProjectionState &h,
                                  int64_t requested) {
  auto out = e.point;
  out.state = KIRINO_PROJECTION_UNKNOWN;
  out.reason = KIRINO_PROJECTION_NO_UTC;
  if (!out.has_media_binding || h.limited) {
    out.reason = h.limited ? KIRINO_PROJECTION_LIMIT : KIRINO_PROJECTION_NO_EVIDENCE;
    return out;
  }
  if (h.conflicting) {
    out.state = KIRINO_PROJECTION_AMBIGUOUS;
    out.reason = KIRINO_PROJECTION_CONFLICT;
    return out;
  }
  const auto &p = out.value.mmt;
  if (p.leap_indicator == 3 || p.applied_leap_correction || h.calendar_domain_unresolved)
    return out;
  const MMTClockReceipt *clock = nullptr;
  for (const auto &n : h.ntp)
    if (!clock || n.offset > clock->offset)
      clock = &n;
  if (!clock || !clock->qualified || clock->leap != p.leap_indicator)
    return out;
  int64_t point = 0, delta = 0;
  if (!clock || !utc({p.pts.ntp32_32, p.pts.ticks, p.pts.timescale}, clock->era, point) ||
      !checked_add(requested, e.clock_offset_us, delta) || !checked_add(point, delta, point))
    return out;
  if (int32_t((p.pts.ntp32_32 >> 63) ? 0 : 1) != clock->era)
    return out;
  if (h.calendar) {
    const auto *before = h.calendar->before ? &*h.calendar->before : nullptr;
    const auto *after = h.calendar->after ? &*h.calendar->after : nullptr;
    if (!before || !after)
      return out;
    const auto calendar = h.calendar->unix_ms * INT64_C(1000);
    int64_t before_lower = 0, after_upper = 0;
    if (!checked_sub(before->utc, before->uncertainty_us, before_lower) ||
        !checked_add(after->utc, after->uncertainty_us, after_upper))
      return out;
    if (calendar + 500000 < before_lower || calendar - 500000 > after_upper) {
      out.state = KIRINO_PROJECTION_AMBIGUOUS;
      out.reason = KIRINO_PROJECTION_CONFLICT;
      return out;
    }
  }
  int64_t lower = 0, upper = 0;
  if (!checked_sub(point, clock->uncertainty_us, lower) ||
      !checked_add(point, clock->uncertainty_us, upper) || !checked_add(upper, 1, upper))
    return out;
  out.utc_lower = micros(lower);
  out.utc_upper = micros(upper);
  out.state = KIRINO_PROJECTION_KNOWN;
  out.reason = KIRINO_PROJECTION_NO_REASON;
  return out;
}
} // namespace

KirinoClockPointView project_mmt_clock(const KirinoClockEvidence &e, const MMTClockHistory &h,
                                       int64_t requested) {
  const auto source = std::get<std::shared_ptr<const MMTClockRoot>>(e.source);
  const bool conflict = std::any_of(h.conflicts.begin(), h.conflicts.end(), [&](const auto &r) {
    return r->context == source->context && r->package == source->package &&
           r->asset == source->asset && r->packet == source->packet &&
           r->source_packet == source->source_packet &&
           r->route_generation == source->route_generation &&
           r->timestamp.sequence == source->timestamp.sequence;
  });
  return project_with(
      e, {h.limited, h.conflicting || conflict, h.calendar_domain_unresolved, h.ntp, h.calendar},
      requested);
}

KirinoClockPointView MMTClockJournal::project(const KirinoClockEvidence &e,
                                              int64_t requested) const {
  const auto source = std::get<std::shared_ptr<const MMTClockRoot>>(e.source);
  const bool conflict = std::any_of(mappings_.begin(), mappings_.end(), [&](const auto &entry) {
    return entry.conflict && entry.source == source;
  });
  return project_with(e,
                      {limited_ || mapping_limited_ || binding_limited_, conflicting_ || conflict,
                       calendar_domain_unresolved_, std::span(ntp_).first(ntp_count_),
                       applied_calendar()},
                      requested);
}
} // namespace kirino::timing
