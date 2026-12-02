// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "input/input_internal.hpp"
#include "mmt/application_data.hpp"
#include "mmt/association.hpp"
#include "mmt/parser.hpp"
#include "si_internal.hpp"
#include "timing/mmt_clock_journal.hpp"
#include "timing/mmt_origin_head.hpp"
#include <algorithm>

namespace kirino::analysis {
namespace {
KirinoAnalysisConfig normalize(KirinoAnalysisConfig c) {
  if (c.mode != KIRINO_ANALYSIS_FINITE && c.mode != KIRINO_ANALYSIS_CONTINUOUS)
    throw api::Error{KIRINO_INVALID_DATA};
  if (!c.max_bytes)
    c.max_bytes = 1024 * 1024;
  if (!c.max_sections)
    c.max_sections = 256;
  if (!c.max_events)
    c.max_events = 256;
  if (!c.max_input_bytes)
    c.max_input_bytes = 64 * 1024 * 1024;
  if (!c.max_parsed_bytes)
    c.max_parsed_bytes = 4 * 1024 * 1024;
  if (!c.max_snapshots)
    c.max_snapshots = 32;
  if (!c.max_snapshot_bytes)
    c.max_snapshot_bytes = 16 * 1024 * 1024;
  if (!c.max_retained_bytes)
    c.max_retained_bytes = 16 * 1024 * 1024;
  return c;
}

mmt::Limits limits(const KirinoAnalysisConfig &c) {
  mmt::Limits l;
  l.parser.bytes = std::min(c.max_bytes, c.max_retained_bytes / 4);
  l.catalog.bytes = std::min(c.max_parsed_bytes, c.max_retained_bytes / 2);
  l.caller_retention.bytes = c.max_retained_bytes;
  l.max_information_sections = c.max_sections;
  l.max_information_events = c.max_events;
  l.max_information_subjects = c.max_sections;
  return l;
}

KirinoSITextView text(const mmt::Text &t) {
  return {reinterpret_cast<const uint8_t *>(t.bytes.data()),
          t.bytes.size(),
          t.invalid_count ? nullptr : t.bytes.data(),
          t.invalid_count ? 0 : t.bytes.size(),
          !t.invalid_count,
          t.invalid_count,
          KIRINO_SI_TEXT_UTF8};
}

KirinoSISourceView source(const mmt::TableSource &s) {
  KirinoSISourceView v{};
  v.kind = KIRINO_TRANSPORT_MMT;
  v.table_id = s.table_id;
  v.value.mmt = {mmt::context_view(s.context), s.packet_id};
  return v;
}

KirinoSISubjectView subject(const mmt::TableSource &s, uint16_t sid) {
  KirinoSISubjectView v{};
  v.kind = KIRINO_TRANSPORT_MMT;
  v.actual = s.table_id == 0x8b || s.table_id == 0x9f;
  v.value.mmt = {mmt::context_view(s.context), s.original_network_id, s.tlv_stream_id, sid};
  return v;
}

KirinoSIState quality(KirinoAcquisitionItem i) {
  switch (i.state) {
  case KIRINO_ACQUISITION_AVAILABLE:
  case KIRINO_ACQUISITION_ABSENT:
    return KIRINO_SI_COMPLETE;
  case KIRINO_ACQUISITION_UNOBSERVED:
  case KIRINO_ACQUISITION_UNSUPPORTED:
    return KIRINO_SI_MISSING;
  default:
    return i.reasons & KIRINO_ACQUISITION_REASON_INVALID ? KIRINO_SI_INVALID : KIRINO_SI_PARTIAL;
  }
}

uint64_t ntp(const std::array<uint8_t, 48> &header, size_t offset) {
  uint64_t value = 0;
  for (size_t i = 0; i < 8; ++i)
    value = (value << 8) | header[offset + i];
  return value;
}

struct Projection {
  std::unique_ptr<Reservation> reservation;
  std::shared_ptr<const mmt::Information> root;
  std::optional<KirinoServiceID> selected;
  std::vector<KirinoSIServiceView> services;
  std::vector<KirinoSIComponentView> components;
  std::vector<KirinoSIServiceDetailsView> descriptions;
  std::vector<KirinoSIEventView> events;
  std::vector<KirinoSIProgramView> programs;
  std::vector<KirinoSIMMTExtendedItemView> items;
  std::vector<KirinoSIGenreView> genres;
  KirinoSIMMTEvidenceView evidence{};
  std::vector<KirinoSIMMTFlowBindingView> flows;
  std::vector<KirinoSIMMTNTPView> ntp;
  std::vector<KirinoSIMMTMPTEvidenceView> mpts;
  std::vector<KirinoSIMMTAssetTimingView> assets;
  std::vector<KirinoSIMMTMPUTimestampView> timestamps;
  std::vector<KirinoSIMMTExtendedTimestampView> extended_timestamps;
};

size_t add(size_t a, size_t n, size_t width = 1) {
  if (n > (SIZE_MAX - a) / width)
    throw Limit{};
  return a + n * width;
}

std::shared_ptr<const Projection> project(std::shared_ptr<const mmt::Information> root,
                                          const std::shared_ptr<Budget> &budget,
                                          std::optional<KirinoServiceID> selected) {
  size_t services = 0, components = 0, descriptions = 0, programs = 0, events = 0, items = 0,
         genres = 0;
  size_t flows = 0, ntps = 0, mpts = 0, assets = 0, timestamps = 0, extended = 0;
  if (root) {
    if (root->inventory) {
      services = root->inventory->services.size();
      components = root->inventory->tracks.size();
    }
    for (const auto &t : root->descriptions)
      descriptions = add(descriptions, t->services.size());
    programs = add(0, root->programs.size(), 2);
    for (const auto &p : root->programs)
      for (const auto &s : {p->present, p->following})
        if (s->event) {
          events = add(events, 1);
          items = add(items, s->event->extended_items.size());
          genres = add(genres, s->event->genres.size());
        }
    flows = root->flows.size();
    ntps = root->ntp.size();
    mpts = root->mpt_evidence.size();
    for (const auto &mpt : root->mpt_evidence) {
      assets = add(assets, mpt->assets.size());
      for (const auto &asset : mpt->assets) {
        timestamps = add(timestamps, asset.timestamps.size());
        extended = add(extended, asset.extended_timestamps.size());
      }
    }
  }
  size_t charge = sizeof(Projection) + 128;
  charge = add(charge, services, sizeof(KirinoSIServiceView));
  charge = add(charge, components, sizeof(KirinoSIComponentView));
  charge = add(charge, descriptions, sizeof(KirinoSIServiceDetailsView));
  charge = add(charge, programs, sizeof(KirinoSIProgramView));
  charge = add(charge, events, sizeof(KirinoSIEventView));
  charge = add(charge, items, sizeof(KirinoSIMMTExtendedItemView));
  charge = add(charge, genres, sizeof(KirinoSIGenreView));
  charge = add(charge, flows, sizeof(KirinoSIMMTFlowBindingView));
  charge = add(charge, ntps, sizeof(KirinoSIMMTNTPView));
  charge = add(charge, mpts, sizeof(KirinoSIMMTMPTEvidenceView));
  charge = add(charge, assets, sizeof(KirinoSIMMTAssetTimingView));
  charge = add(charge, timestamps, sizeof(KirinoSIMMTMPUTimestampView));
  charge = add(charge, extended, sizeof(KirinoSIMMTExtendedTimestampView));
  auto reservation = std::make_unique<Reservation>(budget, Usage{0, charge, charge, 0});
  auto out = std::make_shared<Projection>();
  out->reservation = std::move(reservation);
  out->root = std::move(root);
  out->selected = selected;
  out->services.reserve(services);
  out->components.reserve(components);
  out->descriptions.reserve(descriptions);
  out->programs.reserve(programs);
  out->events.reserve(events);
  out->items.reserve(items);
  out->genres.reserve(genres);
  out->flows.reserve(flows);
  out->ntp.reserve(ntps);
  out->mpts.reserve(mpts);
  out->assets.reserve(assets);
  out->timestamps.reserve(timestamps);
  out->extended_timestamps.reserve(extended);
  if (!out->root)
    return out;
  if (const auto &inventory = out->root->inventory) {
    for (const auto &s : inventory->services) {
      if (selected && s.id.value != selected->value)
        continue;
      const auto begin = out->components.size();
      for (const auto &t : inventory->tracks) {
        if (t->data.description.service.value != s.id.value)
          continue;
        const auto track = t->track_view();
        KirinoSIComponentView v{};
        v.transport = track.transport;
        v.id = track.id;
        v.has_component_tag = t->data.description.component_tag.has_value();
        v.component_tag = t->data.description.component_tag.value_or(0);
        v.languages = t->data.languages.data();
        v.language_count = t->data.languages.size();
        v.declared_audio_layout = t->data.description.audio.declared_layout;
        v.has_main_component = t->data.description.audio.has_main_component;
        v.main_component = t->data.description.audio.main_component;
        if (const auto &asset = t->data.description.mmt_asset) {
          v.details.mmt.has_identifier_provenance = true;
          v.details.mmt.identifier_type = asset->identifier_type;
          v.details.mmt.identifier_scheme = asset->scheme;
        }
        out->components.push_back(v);
      }
      KirinoSIServiceView v{};
      v.transport.kind = KIRINO_TRANSPORT_MMT;
      v.transport.value.mmt = {mmt::context_view(s.transport.context),
                               {s.transport.package.data(), s.transport.package.size()}};
      v.id = s.id;
      v.state = s.mpt_acquired ? KIRINO_SI_COMPLETE : KIRINO_SI_PARTIAL;
      v.details.mmt = {s.mpt_acquired, s.mpt_source_packet.has_value(),
                       s.mpt_source_packet.value_or(0), s.unsupported_assets};
      v.component_count = out->components.size() - begin;
      if (v.component_count)
        v.components = out->components.data() + begin;
      out->services.push_back(v);
    }
  }
  for (const auto &table : out->root->descriptions)
    for (const auto &s : table->services) {
      KirinoSIServiceDetailsView v{};
      v.subject = subject(table->source, s.service_id);
      v.association = mmt::associate(*out->root, table->source, s.service_id, table->version, 1);
      if (selected && (v.association.state != KIRINO_SI_ASSOCIATION_BOUND ||
                       v.association.service.value != selected->value))
        continue;
      v.source = source(table->source);
      v.service_type = s.service_type;
      v.has_service_type = true;
      v.eit_schedule = s.eit_schedule;
      v.eit_present_following = s.eit_present_following;
      v.free_ca_mode = s.free_ca_mode;
      v.running_status = s.running_status;
      v.version = table->version;
      v.observed_offset = table->observed_offset;
      v.provider = text(s.provider);
      v.name = text(s.name);
      out->descriptions.push_back(v);
    }
  for (const auto &p : out->root->programs)
    for (const auto &section : {p->present, p->following}) {
      const auto key = subject(p->subject.source, p->subject.service_id);
      KirinoSIProgramView program{};
      program.subject = key;
      program.source = source(p->subject.source);
      program.association = mmt::associate(*out->root, p->subject.source, p->subject.service_id,
                                           p->version, uint8_t(1u << section->number));
      if (selected && (program.association.state != KIRINO_SI_ASSOCIATION_BOUND ||
                       program.association.service.value != selected->value))
        continue;
      program.following = section->number == 1;
      program.has_publication = true;
      program.version = p->version;
      program.observed_offset = section->observed_offset;
      program.event_count = section->event.has_value();
      out->programs.push_back(program);
      if (!section->event)
        continue;
      const auto &e = *section->event;
      KirinoSIEventView v{};
      v.subject = key;
      v.source = program.source;
      v.association = program.association;
      v.event_id = e.id;
      v.following = program.following;
      if (e.start_unix_ms)
        v.start_time = {*e.start_unix_ms, 1000, 0, true};
      if (e.duration_seconds)
        v.duration = {*e.duration_seconds, 1, 0, true};
      v.running_status = e.running_status;
      v.free_ca_mode = e.free_ca_mode;
      v.version = p->version;
      v.observed_offset = section->observed_offset;
      v.state = KIRINO_SI_COMPLETE;
      auto &d = v.details.mmt;
      d.language = {reinterpret_cast<const uint8_t *>(e.language.data()), e.language.size()};
      d.title = text(e.title);
      d.description = text(e.description);
      d.extended_description = text(e.extended_description);
      const auto item_begin = out->items.size();
      for (const auto &item : e.extended_items)
        out->items.push_back({text(item.description), text(item.value)});
      d.extended_item_count = out->items.size() - item_begin;
      if (d.extended_item_count)
        d.extended_items = out->items.data() + item_begin;
      d.raw_descriptors = d.fragment_structure = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
      const auto genre_begin = out->genres.size();
      for (const auto &g : e.genres)
        out->genres.push_back({g[0], g[1], g[2], g[3]});
      v.genre_count = out->genres.size() - genre_begin;
      if (v.genre_count)
        v.genres = out->genres.data() + genre_begin;
      out->events.push_back(v);
    }
  for (const auto &flow : out->root->flows)
    out->flows.push_back({mmt::context_view(flow->context), network_flow(flow->flow),
                          flow->generation, flow->observed_offset});
  for (const auto &observation : out->root->ntp) {
    const auto &header = observation->header;
    out->ntp.push_back({network_flow(observation->flow), uint8_t((header[0] >> 3) & 7),
                        uint8_t(header[0] & 7), uint8_t(header[0] >> 6), header[1], ntp(header, 16),
                        ntp(header, 24), ntp(header, 32), ntp(header, 40),
                        observation->observed_offset});
  }
  for (const auto &mpt : out->root->mpt_evidence) {
    const auto asset_begin = out->assets.size();
    for (const auto &asset : mpt->assets) {
      KirinoSIMMTAssetTimingView value{};
      value.asset_id = {asset.asset.data(), asset.asset.size()};
      value.packet_id = asset.packet_id;
      value.has_declared_timescale = asset.declared_timescale.has_value();
      value.declared_timescale = asset.declared_timescale.value_or(0);
      const auto timestamp_begin = out->timestamps.size(),
                 extended_begin = out->extended_timestamps.size();
      for (const auto &timestamp : asset.timestamps)
        out->timestamps.push_back({timestamp.sequence, timestamp.ntp});
      for (const auto &timestamp : asset.extended_timestamps)
        out->extended_timestamps.push_back(
            {timestamp.sequence, timestamp.pts_offset_type, timestamp.leap_indicator,
             timestamp.decoding_time_offset, timestamp.dts_pts_offsets.data(),
             timestamp.pts_offsets.data(), timestamp.dts_pts_offsets.size(),
             timestamp.pts_offsets.size(), timestamp.uniform_pts_offsets});
      value.timestamp_count = out->timestamps.size() - timestamp_begin;
      value.extended_timestamp_count = out->extended_timestamps.size() - extended_begin;
      if (value.timestamp_count)
        value.timestamps = out->timestamps.data() + timestamp_begin;
      if (value.extended_timestamp_count)
        value.extended_timestamps = out->extended_timestamps.data() + extended_begin;
      out->assets.push_back(value);
    }
    KirinoSIMMTMPTEvidenceView value{};
    value.id = mpt->id;
    value.transport.kind = KIRINO_TRANSPORT_MMT;
    value.transport.value.mmt = {mmt::context_view(mpt->service.context),
                                 {mpt->service.package.data(), mpt->service.package.size()}};
    value.source_packet_id = mpt->source_packet_id;
    value.version = mpt->version;
    value.mode = mpt->mode;
    value.route_generation = mpt->route_generation;
    value.observed_offset = mpt->input_range.begin;
    value.asset_count = out->assets.size() - asset_begin;
    if (value.asset_count)
      value.assets = out->assets.data() + asset_begin;
    out->mpts.push_back(value);
  }
  auto &evidence = out->evidence;
  evidence.flow_bindings = out->flows.data();
  evidence.flow_binding_count = out->flows.size();
  evidence.ntp_observations = out->ntp.data();
  evidence.ntp_observation_count = out->ntp.size();
  evidence.mpt_observations = out->mpts.data();
  evidence.mpt_observation_count = out->mpts.size();
  return out;
}
} // namespace

struct MMTState::Impl {
  KirinoAnalysisConfig config;
  std::shared_ptr<Budget> budget;
  std::unique_ptr<Reservation> owner;
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity{
      nullptr, kirino_source_identity_release};
  mmt::Budget parser_budget;
  std::unique_ptr<mmt::Parser> parser;
  std::unique_ptr<KirinoMMTApplicationData, decltype(&kirino_mmt_application_data_release)>
      application_data{nullptr, kirino_mmt_application_data_release};
  std::unique_ptr<timing::MMTClockJournal> clocks;
  timing::RecordingOriginState recording_origin;
  std::shared_ptr<const mmt::Information> root;
  std::shared_ptr<const Projection> projection;
  KirinoObservationID observation{};
  mmt::InformationState acquired;
  uint64_t state_revision = 0;
  uint64_t input_bytes = 0, next_offset = 0, sequence = 0;
  enum class Phase { collecting, reacquiring, finished, incomplete_eof };
  Phase phase = Phase::collecting;
  uint64_t discarded = 0, previous_invalid = 0;
  bool has_offset = false;
  uint64_t acquisition_begin = 0;
  std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)> pending_seed{
      nullptr, kirino_recording_origin_release};
  KirinoStatus terminal = KIRINO_OK;
  // Recording origin evidence from the demux's parser: the acquisition and
  // native epoch of its last sample with the parser diagnostics then, the
  // earliest reported head component, the head anchor waiting for an NTP
  // receipt, and whether this interval may still give an unanchored candidate.
  uint64_t recording_acquisition = 0, recording_native = 0, recording_malformed = 0,
           recording_discontinuities = 0, recording_configuration_changes = 0, recording_breaks = 0;
  std::shared_ptr<const KirinoClockEvidence> head_first, head_anchor;
  KirinoTime head_first_media{};
  bool head_rounded = false;
  std::optional<uint64_t> head_anchor_revision;
  bool candidate_closed = false;
  bool recording_origin_seeded = false;
  std::shared_ptr<const timing::MMTClockRoot> certificate_root;
  int64_t certificate_timeline = 0;
  uint64_t certificate_begin = 0, certificate_head_end = 0;

  void seal_head_certificate() {
    const auto &v = recording_origin.view();
    if (recording_origin_seeded || !certificate_root || acquisition_begin ||
        certificate_head_end > next_offset || !v.head_coverage || !v.estimated_utc.valid ||
        v.reliability != KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED ||
        v.precision != KIRINO_RECORDING_PRECISION_BOUNDED)
      return;
    try {
      auto proof = std::make_shared<timing::MMTOriginHeadCertificate>();
      proof->reservation = std::make_unique<Reservation>(
          budget, Usage{0, 0, sizeof(*proof) + certificate_root->package.size() + 256, 1});
      proof->observation = observation;
      proof->origin_identity = v.origin_identity;
      proof->continuity_identity = v.continuity_identity;
      proof->coverage_begin = certificate_begin;
      proof->coverage_end = next_offset;
      proof->timeline_origin_us = certificate_timeline;
      proof->context = certificate_root->context;
      proof->flow = certificate_root->flow;
      proof->package = certificate_root->package;
      recording_origin.set_mmt_head(std::move(proof));
      certificate_root.reset();
    } catch (const Limit &) {
      certificate_root.reset();
    } catch (const std::bad_alloc &) {
      certificate_root.reset();
    }
  }

  // What decided the last unknown candidate projection: the journal revision
  // and the sample's leap fields and NTP era. A later sample that agrees on all
  // of them projects the same way, since descriptor offsets cannot overflow it.
  struct CandidateAttempt {
    uint64_t revision;
    uint8_t leap;
    int64_t correction;
    bool era;
    bool operator==(const CandidateAttempt &) const = default;
  };

  std::optional<CandidateAttempt> candidate_attempt;

  explicit Impl(KirinoAnalysisConfig c, std::shared_ptr<Budget> shared)
      : config(normalize(c)), budget(shared ? std::move(shared) : std::make_shared<Budget>(config)),
        owner(std::make_unique<Reservation>(
            budget, Usage{0, 0,
                          sizeof(Impl) + sizeof(Budget) + sizeof(MMTState) +
                              sizeof(KirinoAnalysis) + sizeof(Reservation) + 512,
                          0})),
        parser_budget(limits(config), budget->retained) {
    if (config.identity) {
      kirino_source_identity_retain(config.identity);
      identity.reset(config.identity);
    } else {
      KirinoSourceIdentity *created = nullptr;
      const auto status = create_source_identity(budget->retained, &created);
      if (status != KIRINO_OK)
        throw api::Error{status};
      identity.reset(created);
    }
    const auto status = next_acquisition(*identity, observation);
    if (status != KIRINO_OK)
      throw api::Error{status};
    // MMT timestamps carry no 33-bit cycle, so an assumed relation is taken as observed.
    recording_origin.initialize(
        observation, {KIRINO_TRANSPORT_MMT, {}}, budget,
        {config.assume_origin_continuity, config.assumed_elapsed_limit, false});
    parser = std::make_unique<mmt::Parser>(
        observation, identity->catalog, observation.acquisition_epoch, parser_budget,
        mmt::Collection::information, selection::parse(config.selection));
    if (config.observe_clock) {
      clocks = timing::MMTClockJournal::create(budget, observation);
      parser->set_information_sink(clocks.get());
    }
  }

  bool ended() const { return phase == Phase::finished || phase == Phase::incomplete_eof; }

  bool current_parser() const {
    return phase == Phase::collecting || (phase == Phase::finished && terminal == KIRINO_OK);
  }

  KirinoStatus update(KirinoStatus status) {
    if (status == KIRINO_OK) {
      const auto next = parser->information();
      const auto state = parser->information_state();
      if (root != next || acquired.revision != state.revision)
        ++state_revision;
      root = next;
      acquired = state;
    } else {
      if (application_data)
        application_data->invalidate(status);
      if (status == KIRINO_LIMIT && config.mode == KIRINO_ANALYSIS_CONTINUOUS)
        phase = Phase::reacquiring;
      else {
        terminal = status;
        phase = Phase::finished;
      }
      ++state_revision;
      const auto reason = status == KIRINO_LIMIT ? KIRINO_ACQUISITION_REASON_LIMIT
                                                 : KIRINO_ACQUISITION_REASON_INVALID;
      for (auto *item : {&acquired.inventory, &acquired.services, &acquired.events, &acquired.clock,
                         &acquired.clock_mapping, &acquired.route_evidence, &acquired.ntp_evidence,
                         &acquired.mpt_evidence}) {
        item->state = item->state == KIRINO_ACQUISITION_AVAILABLE ? KIRINO_ACQUISITION_STALE
                                                                  : KIRINO_ACQUISITION_PARTIAL;
        item->reasons |= reason;
      }
    }
    return status;
  }

  KirinoStatus start_epoch(uint64_t offset, KirinoObservationID *out) {
    KirinoObservationID next{};
    const auto allocated = next_acquisition(*identity, next);
    if (allocated != KIRINO_OK)
      return allocated;
    previous_invalid += std::min(parser->diagnostics().malformed, UINT64_MAX - previous_invalid);
    if (application_data)
      application_data->begin_epoch(next);
    const auto status = parser->reset(next);
    if (status != KIRINO_OK)
      return status;
    projection.reset();
    root.reset();
    acquired = {};
    if (clocks)
      clocks->reset(next);
    certificate_root.reset();
    head_first.reset();
    head_anchor.reset();
    observation = next;
    has_offset = true;
    next_offset = offset;
    acquisition_begin = offset;
    phase = Phase::collecting;
    terminal = KIRINO_OK;
    ++state_revision;
    if (out)
      *out = next;
    return KIRINO_OK;
  }

  // The service transport bytes live in the evidence's clock root.
  static KirinoServiceTransportView transport(const KirinoClockEvidence &e) {
    KirinoServiceTransportView out{};
    out.kind = KIRINO_TRANSPORT_MMT;
    out.value.mmt = {e.point.value.mmt.track.value.mmt.context,
                     e.point.value.mmt.track.value.mmt.package_id};
    return out;
  }

  // A loss may keep the native epoch, so the clock's breaks also separate
  // intervals.
  uint64_t continuity(const KirinoClockEvidence &e) const {
    return (e.point.media_observation.acquisition_epoch << 32) |
           ((e.native_epoch + recording_breaks) & 0xffffffff);
  }

  void lose_recording_continuity() {
    recording_origin.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
    certificate_root.reset();
    head_first.reset();
    head_anchor.reset();
    candidate_closed = true;
  }

  // MMT media time is NTP time: the sample's UTC lies in the projected range at
  // its own begin time, so the clock relation is that single time.
  void observe_anchor(const KirinoClockEvidence &e, const KirinoClockPointView &utc, bool head,
                      bool rounded = false) {
    const auto source = identity->id;
    const auto service = e.point.service;
    const auto offset = e.point.physical_offset;
    const auto interval = continuity(e);
    auto lower = utc.utc_lower, upper = utc.utc_upper;
    if (rounded && (!timing::checked_sub(lower.value, 1, lower.value) ||
                    !timing::checked_add(upper.value, 1, upper.value)))
      return;
    recording_origin.observe_utc_anchor(
        {source, service, offset, lower, upper, interval, head, timing::micros(rounded ? 2 : 1)});
    recording_origin.observe_clock_relation({source, service, offset, timing::micros(e.begin_us),
                                             timing::micros(e.begin_us), interval});
    seal_head_certificate();
  }

  // The head anchor is projected again only after the journal changed.
  void try_head_anchor() {
    if (!head_anchor)
      return;
    if (!clocks ||
        recording_origin.view().reliability == KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED) {
      head_anchor.reset();
      return;
    }
    if (head_anchor_revision == clocks->revision())
      return;
    head_anchor_revision = clocks->revision();
    const auto projected = clocks->project(*head_anchor, head_anchor->begin_us);
    // A contradicting journal is reported; an unresolved one stays pending.
    recording_origin.observe_mapping_conflict(projected.state == KIRINO_PROJECTION_AMBIGUOUS);
    if (projected.state != KIRINO_PROJECTION_KNOWN)
      return;
    const auto e = std::move(head_anchor);
    head_anchor.reset();
    observe_anchor(*e, projected, true, head_rounded);
  }

  void advance(size_t size, uint64_t offset, bool dropped) {
    next_offset = offset + size;
    has_offset = true;
    input_bytes += std::min<uint64_t>(size, UINT64_MAX - input_bytes);
    if (dropped)
      discarded += std::min<uint64_t>(size, UINT64_MAX - discarded);
    ++sequence;
  }
};

MMTState::MMTState(KirinoAnalysisConfig c, std::shared_ptr<Budget> budget)
    : impl(std::make_unique<Impl>(c, std::move(budget))) {}

MMTState::~MMTState() { set_application_data(nullptr, {}); }

KirinoStatus MMTState::set_application_data(KirinoMMTApplicationData *data,
                                            KirinoServiceID service) {
  auto &a = *impl;
  auto *previous = a.application_data.get();
  if (data) {
    if (!service.value || !service.source.value)
      return KIRINO_INVALID_DATA;
    if (service.source.value != a.observation.source.value)
      return KIRINO_SOURCE_CHANGED;
    if (a.identity->catalog->service_transport(service) != KIRINO_TRANSPORT_MMT)
      return KIRINO_INVALID_DATA;
    if (a.ended())
      return a.terminal == KIRINO_OK ? KIRINO_END : a.terminal;
    const auto status = data->attach(this, a.observation, service);
    if (status != KIRINO_OK)
      return status;
  }
  if (previous && previous != data)
    previous->detach();
  a.parser->set_application_sink(data, service);
  if (previous != data) {
    kirino_mmt_application_data_retain(data);
    a.application_data.reset(data);
  }
  return KIRINO_OK;
}

KirinoSourceIdentity *MMTState::identity() const { return impl->identity.get(); }

bool MMTState::continuous() const { return impl->config.mode == KIRINO_ANALYSIS_CONTINUOUS; }

std::shared_ptr<Budget> MMTState::budget() const { return impl->budget; }

bool MMTState::has_offset() const { return impl->has_offset; }

timing::RecordingOriginState &MMTState::recording_origin() { return impl->recording_origin; }

const timing::RecordingOriginState &MMTState::recording_origin() const {
  return impl->recording_origin;
}

KirinoClockSnapshot *MMTState::clock_snapshot() {
  return impl->clocks
             ? impl->clocks->snapshot(impl->clocks->acquisition(), impl->recording_origin.view(),
                                      impl->recording_origin.transport_owner())
             : nullptr;
}

KirinoClockPublication *MMTState::clock_publication() {
  return impl->clocks ? impl->clocks->publication(impl->recording_origin.view(),
                                                  impl->recording_origin.transport_owner())
                      : nullptr;
}

bool MMTState::has_pending_dvr_origin(const KirinoRecordingOrigin &raw, KirinoServiceID service,
                                      uint64_t identity, int64_t timeline) const {
  const auto &pending = impl->pending_seed;
  return pending && pending->mmt_head && !pending->mmt_head->native_head && raw.mmt_head &&
         pending->view.service.value == service.value &&
         pending->view.service.source.value == service.source.value &&
         pending->view.origin_identity == identity &&
         pending->mmt_head->source_revision == raw.view.revision &&
         pending->mmt_head->observation.source.value == raw.mmt_head->observation.source.value &&
         pending->mmt_head->observation.acquisition_epoch ==
             raw.mmt_head->observation.acquisition_epoch &&
         pending->mmt_head->origin_identity == raw.mmt_head->origin_identity &&
         pending->mmt_head->timeline_origin_us == timeline;
}

KirinoStatus MMTState::seed_recording_origin(const KirinoRecordingOrigin &seed) {
  auto &a = *impl;
  const auto &v = seed.view;
  if (v.transport.kind != KIRINO_TRANSPORT_MMT)
    return KIRINO_UNSUPPORTED;
  if (a.has_offset)
    return KIRINO_INVALID_DATA;
  if (v.source.value != a.identity->id.value)
    return KIRINO_SOURCE_CHANGED;
  if (!v.media_origin.valid) {
    a.pending_seed.reset();
    return KIRINO_OK;
  }
  if (!v.service.value || v.service.source.value != a.identity->id.value)
    return KIRINO_INVALID_DATA;
  if (a.config.selection.kind == KIRINO_SERVICE_CANONICAL) {
    const auto selected = a.config.selection.value.canonical;
    if (selected.source.value != v.service.source.value || selected.value != v.service.value)
      return KIRINO_INVALID_DATA;
  }
  a.recording_origin_seeded = true;
  a.certificate_root.reset();
  auto *retained = const_cast<KirinoRecordingOrigin *>(&seed);
  kirino_recording_origin_retain(retained);
  a.pending_seed.reset(retained);
  return KIRINO_OK;
}

void MMTState::confirm_recording_service(const mmt::Parser &parser) {
  auto &a = *impl;
  if (!a.pending_seed || !a.current_parser() || !a.root || !a.root->inventory ||
      parser.identity_registry() != a.identity->catalog.get())
    return;
  const auto selected = parser.selection_info();
  if (selected.acquisition.state != KIRINO_ACQUISITION_AVAILABLE ||
      !selected.selected_service.value)
    return;
  const auto media = parser.information();
  if (!media || !media->inventory)
    return;
  const auto current = std::find_if(
      media->inventory->services.begin(), media->inventory->services.end(), [&](const auto &s) {
        return s.id.value == selected.selected_service.value && s.mpt_acquired;
      });
  if (current == media->inventory->services.end())
    return;
  const auto raw = std::find_if(
      a.root->inventory->services.begin(), a.root->inventory->services.end(), [&](const auto &s) {
        return s.id.value == current->id.value && s.transport == current->transport &&
               s.mpt_acquired && s.mpt_source_packet == current->mpt_source_packet;
      });
  if (raw == a.root->inventory->services.end())
    return;
  const auto raw_generation = mmt::route_generation(a.root.get(), current->transport.context);
  const auto media_generation = mmt::route_generation(media.get(), current->transport.context);
  const auto current_route = [](const auto &service, uint64_t generation) {
    return generation && service.mpt_source_packet &&
           (service.mpt_route_generation == generation ||
            (!service.mpt_route_generation && generation == 1));
  };
  if (!current_route(*raw, raw_generation) || !current_route(*current, media_generation))
    return;
  const auto raw_flow =
      std::find_if(a.root->flows.begin(), a.root->flows.end(),
                   [&](const auto &f) { return f->context == current->transport.context; });
  const auto media_flow =
      std::find_if(media->flows.begin(), media->flows.end(),
                   [&](const auto &f) { return f->context == current->transport.context; });
  if (raw_flow == a.root->flows.end() || media_flow == media->flows.end() ||
      (*raw_flow)->flow != (*media_flow)->flow)
    return;
  const auto &seed = *a.pending_seed;
  const auto &v = seed.view;
  const auto &transport = v.transport.value.mmt;
  const bool matches = v.service.source.value == current->id.source.value &&
                       v.service.value == current->id.value &&
                       mmt::context_matches(transport.context, current->transport.context) &&
                       transport.package_id.size == current->transport.package.size() &&
                       (!transport.package_id.size ||
                        (transport.package_id.data &&
                         std::equal(current->transport.package.begin(),
                                    current->transport.package.end(), transport.package_id.data)));
  bool admitted = matches;
  if (seed.mmt_head && !seed.mmt_head->native_head) {
    const auto &proof = *seed.mmt_head;
    admitted = admitted && current->transport.context == proof.context &&
               (*media_flow)->flow == proof.flow && parser.timeline_origin() &&
               *parser.timeline_origin() == proof.timeline_origin_us;
  }
  if (admitted) {
    a.recording_origin.seed(seed);
    if (a.acquisition_begin)
      a.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  }
  a.pending_seed.reset();
}

uint64_t MMTState::clock_revision() const noexcept {
  return impl->clocks ? impl->clocks->revision() : 0;
}

std::optional<timing::MMTClockReceipt> MMTState::application_clock(uint64_t offset) const noexcept {
  return impl->clocks ? impl->clocks->application_clock(offset) : std::nullopt;
}

std::shared_ptr<const KirinoClockEvidence>
MMTState::bind_sample_clock(KirinoSourceIdentity *identity, const mmt::SampleClockInput &sample,
                            const mmt::Parser &parser, mmt::Budget budget) {
  const auto media = parser.information();
  if (identity != impl->identity.get() ||
      parser.identity_registry() != impl->identity->catalog.get() || !impl->clocks || !impl->root ||
      !media || !impl->current_parser() || parser.native_epoch() != sample.header.epoch)
    return {};
  confirm_recording_service(parser);
  try {
    return impl->clocks->bind(sample, *impl->root, *media, std::move(budget));
  } catch (const Limit &) {
    impl->clocks->binding_limit();
    return {};
  } catch (const std::bad_alloc &) {
    impl->clocks->binding_limit();
    return {};
  }
}

void MMTState::observe_recording_continuity(const mmt::Sample &sample, const mmt::Parser &parser) {
  auto &a = *impl;
  const auto acquisition = sample.header.observation.acquisition_epoch,
             native = sample.header.epoch;
  (void)parser;
  // A new acquisition starts a new interval; the epoch that began it already
  // reported the lost head.
  const bool lost =
      acquisition == a.recording_acquisition &&
      (native != a.recording_native || sample.header.malformed_count > a.recording_malformed ||
       sample.header.discontinuity_count > a.recording_discontinuities ||
       sample.header.configuration_changes > a.recording_configuration_changes ||
       sample.header.timeline_breaks > a.recording_breaks);
  if (acquisition != a.recording_acquisition) {
    a.candidate_closed = false;
    a.candidate_attempt.reset();
    a.head_first.reset();
    a.head_anchor.reset();
  }
  a.recording_acquisition = acquisition;
  a.recording_native = native;
  a.recording_malformed = sample.header.malformed_count;
  a.recording_discontinuities = sample.header.discontinuity_count;
  a.recording_configuration_changes = sample.header.configuration_changes;
  // Media time after a break is not continuous with the origin, so the
  // interval gives no unanchored candidate until the next acquisition.
  a.recording_breaks = sample.header.timeline_breaks;
  if (lost)
    a.lose_recording_continuity();
  a.try_head_anchor();
}

void MMTState::certify_recording_head(int64_t timeline, uint64_t begin, uint64_t end,
                                      const std::shared_ptr<const KirinoClockEvidence> &e) {
  auto &a = *impl;
  if (a.recording_origin_seeded || !e || a.acquisition_begin || begin >= end ||
      begin > e->point.physical_offset || end > a.next_offset)
    return;
  if (a.recording_origin.view().head_coverage && a.recording_origin.view().media_origin.valid) {
    if (a.recording_origin.has_mmt_head())
      return;
    a.certificate_root = std::get<std::shared_ptr<const timing::MMTClockRoot>>(e->source);
    a.certificate_timeline = timeline;
    a.certificate_begin = begin;
    a.certificate_head_end = end;
    a.seal_head_certificate();
  }
}

void MMTState::observe_recording_head(const std::shared_ptr<const KirinoClockEvidence> &e,
                                      KirinoTime head_media, size_t component_count,
                                      bool input_head, bool anchor, bool rounded) {
  auto &a = *impl;
  if (!e || !input_head || !head_media.valid || head_media.timescale != 1000000)
    return;
  auto root = std::get<std::shared_ptr<const timing::MMTClockRoot>>(e->source);
  const auto transport = Impl::transport(*e);
  if (a.head_first && a.continuity(*a.head_first) != a.continuity(*e))
    a.head_first.reset();
  if (anchor) {
    a.head_first = e;
    a.head_first_media = head_media;
    a.head_rounded = rounded;
  }
  a.recording_origin.observe_head_media({a.identity->id, e->point.service, transport,
                                         e->point.track, component_count, e->point.physical_offset,
                                         head_media, a.continuity(*e), true, std::move(root)});
  // The earliest component is the head anchor once the head is complete.
  const auto &view = a.recording_origin.view();
  if (!anchor || !a.head_first || view.has_anchor || !view.head_coverage ||
      !view.media_origin.valid || view.media_origin.timescale != 1000000 ||
      view.media_origin.value != a.head_first_media.value ||
      view.reliability == KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED ||
      a.head_anchor == a.head_first)
    return;
  a.head_anchor = a.head_first;
  a.head_anchor_revision.reset();
  a.try_head_anchor();
}

void MMTState::invalidate_recording_head(KirinoRecordingOriginReason reason) {
  impl->recording_origin.lose_continuity(reason);
  impl->certificate_root.reset();
  impl->head_first.reset();
  impl->head_anchor.reset();
  impl->candidate_closed = true;
}

void MMTState::observe_recording_sample(const KirinoClockEvidence &e) {
  auto &a = *impl;
  if (!a.recording_origin.view().head_coverage && !a.recording_origin.transport_owner())
    a.recording_origin.observe_service(
        e.point.service, Impl::transport(e),
        std::get<std::shared_ptr<const timing::MMTClockRoot>>(e.source));
  if (a.candidate_closed || a.head_anchor || !a.clocks ||
      !a.recording_origin.accepts_unanchored_anchor() ||
      e.point.media_observation.acquisition_epoch != a.recording_acquisition ||
      e.native_epoch != a.recording_native)
    return;
  const auto &p = e.point.value.mmt;
  const Impl::CandidateAttempt attempt{a.clocks->revision(), p.leap_indicator,
                                       p.applied_leap_correction, bool(p.pts.ntp32_32 >> 63)};
  if (a.candidate_attempt == attempt)
    return;
  a.candidate_attempt = attempt;
  const auto projected = a.clocks->project(e, e.begin_us);
  if (projected.state != KIRINO_PROJECTION_KNOWN)
    return;
  a.candidate_closed = true;
  a.observe_anchor(e, projected, false);
}

KirinoStatus MMTState::feed(const uint8_t *data, size_t size, uint64_t offset) {
  auto &a = *impl;
  using Phase = Impl::Phase;
  if ((!data && size) || size > UINT64_MAX - offset || (a.has_offset && offset != a.next_offset))
    return KIRINO_INVALID_DATA;
  if (a.ended())
    return a.terminal == KIRINO_OK ? KIRINO_END : a.terminal;
  if (!size)
    return KIRINO_OK;
  // As with TS, a first feed after the head loses it without an explicit epoch.
  if (!a.has_offset)
    a.acquisition_begin = offset;
  if (!a.has_offset && offset)
    a.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  if (a.phase == Phase::reacquiring) {
    // The input dropped since the limit breaks continuity with the origin.
    a.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
    a.head_first.reset();
    a.head_anchor.reset();
    const auto reset = a.start_epoch(offset, nullptr);
    if (reset == KIRINO_LIMIT) {
      a.advance(size, offset, true);
      return KIRINO_OK;
    }
    if (reset != KIRINO_OK)
      return a.update(reset);
  }
  const auto count =
      a.config.mode == KIRINO_ANALYSIS_FINITE
          ? size_t(std::min<uint64_t>(size, a.config.max_input_bytes - a.input_bytes))
          : size;
  const auto status = a.update(a.parser->feed({data, count}, offset));
  a.advance(count, offset, a.phase == Phase::reacquiring);
  a.try_head_anchor();
  if (a.phase == Phase::reacquiring)
    return KIRINO_OK;
  if (status != KIRINO_OK)
    return status;
  return count != size ? a.update(KIRINO_LIMIT) : KIRINO_OK;
}

KirinoStatus MMTState::finish() {
  auto &a = *impl;
  if (a.ended())
    return a.terminal;
  if (a.phase == Impl::Phase::collecting)
    (void)a.update(a.parser->finish());
  a.phase =
      a.phase == Impl::Phase::reacquiring ? Impl::Phase::incomplete_eof : Impl::Phase::finished;
  ++a.state_revision;
  return a.terminal;
}

KirinoStatus MMTState::begin_epoch(uint64_t offset, KirinoObservationID *out) {
  auto &a = *impl;
  if (a.config.mode != KIRINO_ANALYSIS_CONTINUOUS)
    return KIRINO_UNSUPPORTED;
  return api::boundary([&] {
    const auto status = a.start_epoch(offset, out);
    if (status != KIRINO_OK)
      return a.update(status);
    // As with TS, only an epoch that starts after the head loses it.
    if (offset)
      a.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
    a.input_bytes = a.sequence = a.discarded = a.previous_invalid = 0;
    return KIRINO_OK;
  });
}

KirinoAcquisitionSummary MMTState::summary() const {
  KirinoAcquisitionSummary v{};
  const auto &a = *impl;
  const auto &state = a.acquired;
  v.observation = a.observation;
  v.state_revision = a.state_revision;
  if (a.root) {
    v.content_revision = a.root->revision;
    v.typed_content_revision = a.root->typed_revision;
  }
  v.inventory = state.inventory;
  if (a.root && a.root->inventory) {
    const auto &services = a.root->inventory->services;
    const auto complete =
        std::all_of(services.begin(), services.end(), [](const auto &s) { return s.mpt_acquired; });
    v.components = {
        complete ? (services.empty() ? KIRINO_ACQUISITION_ABSENT : KIRINO_ACQUISITION_AVAILABLE)
                 : KIRINO_ACQUISITION_PARTIAL,
        complete ? 0u : uint32_t(KIRINO_ACQUISITION_REASON_INCOMPLETE)};
    if (!a.current_parser()) {
      if (v.components.state == KIRINO_ACQUISITION_AVAILABLE ||
          v.components.state == KIRINO_ACQUISITION_ABSENT)
        v.components.state = KIRINO_ACQUISITION_STALE;
      v.components.reasons |= state.inventory.reasons;
    }
  }
  v.services = state.services;
  v.events = state.events;
  v.clock = state.clock;
  v.clock_mapping = a.clocks ? a.clocks->acquisition() : state.clock_mapping;
  v.clock_mapping_revision = a.clocks ? a.clocks->revision() : 0;
  v.selection = a.parser->selection_info();
  if (a.config.selection.kind == KIRINO_SERVICE_CANONICAL) {
    v.inventory = v.components = v.services = v.events = v.selection.acquisition;
    if (v.selection.acquisition.state == KIRINO_ACQUISITION_AVAILABLE && a.root) {
      const auto selected = v.selection.selected_service;
      const bool tracks =
          a.root->inventory &&
          std::any_of(a.root->inventory->tracks.begin(), a.root->inventory->tracks.end(),
                      [&](const auto &track) {
                        return track->data.description.service.value == selected.value;
                      });
      v.components = {tracks ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_ABSENT, 0};
      v.services = v.events = {};
      const auto merge = [](KirinoAcquisitionItem &out, KirinoAcquisitionItem item) {
        const bool degraded =
            item.state == KIRINO_ACQUISITION_PARTIAL || item.state == KIRINO_ACQUISITION_STALE;
        if (out.state == KIRINO_ACQUISITION_UNOBSERVED ||
            item.state == KIRINO_ACQUISITION_UNSUPPORTED ||
            (out.state != KIRINO_ACQUISITION_UNSUPPORTED && degraded) ||
            (item.state == KIRINO_ACQUISITION_AVAILABLE && out.state == KIRINO_ACQUISITION_ABSENT))
          out.state = item.state;
        out.reasons |= item.reasons;
      };
      const auto bound = [&](KirinoSIAssociationView association) {
        return association.state == KIRINO_SI_ASSOCIATION_BOUND &&
               association.service.value == selected.value;
      };
      for (const auto &table : a.root->descriptions)
        for (const auto &service : table->services)
          if (bound(mmt::associate(*a.root, table->source, service.service_id, table->version, 1)))
            merge(v.services, a.parser->service_state(table->source));
      for (const auto &program : a.root->programs)
        if (bound(mmt::associate(*a.root, program->subject.source, program->subject.service_id,
                                 program->version, 3))) {
          auto item = a.parser->program_state(program->subject);
          if (item.state == KIRINO_ACQUISITION_AVAILABLE && !program->present->event &&
              !program->following->event)
            item.state = KIRINO_ACQUISITION_ABSENT;
          merge(v.events, item);
        }
    }
  }
  if (!a.current_parser()) {
    v.selection.selected_service = {};
    v.selection.acquisition = {KIRINO_ACQUISITION_STALE, state.inventory.reasons};
  }
  v.finished = a.ended();
  v.terminal_status = a.terminal;
  return v;
}

KirinoAnalysisProgress MMTState::progress() const {
  const auto &a = *impl;
  const auto usage = a.budget->usage();
  KirinoAnalysisProgress v{};
  v.observation = a.observation;
  v.input_bytes = a.input_bytes;
  v.next_offset = a.next_offset;
  v.sequence = a.sequence;
  v.discarded_input_bytes = a.discarded;
  v.invalid_sections = a.previous_invalid + a.parser->diagnostics().malformed;
  v.retained_wire_bytes = a.parser_budget.usage(mmt::StorageKind::parser).bytes;
  v.retained_parsed_bytes = a.parser_budget.usage(mmt::StorageKind::catalog).bytes + usage.parsed;
  v.snapshot_bytes = usage.storage;
  v.outstanding_snapshots = usage.handles;
  return v;
}

KirinoSISnapshot *MMTState::snapshot() {
  auto &a = *impl;
  auto out = std::make_unique<KirinoSISnapshot>();
  out->reservation =
      std::make_unique<Reservation>(a.budget, Usage{0, 0, sizeof(KirinoSISnapshot) + 64, 1});
  const auto &state = a.acquired;
  const auto selected = a.config.selection.kind == KIRINO_SERVICE_CANONICAL
                            ? std::optional(summary().selection.selected_service)
                            : std::nullopt;
  if (!a.projection || a.projection->root != a.root ||
      (selected && (!a.projection->selected || a.projection->selected->value != selected->value)))
    a.projection = project(a.root, a.budget, selected);
  out->mmt_projection = a.projection;
  out->mmt_information = a.root;
  const auto &p = *a.projection;
  auto &v = out->view;
  v.services = p.services.data();
  v.service_count = p.services.size();
  v.events = p.events.data();
  v.event_count = p.events.size();
  auto programs = std::make_shared<Roster>();
  const auto charge = add(sizeof(Roster) + 128, p.programs.size(), sizeof(KirinoSIProgramView));
  programs->reservation = std::make_unique<Reservation>(a.budget, Usage{0, charge, charge, 0});
  programs->programs = p.programs;
  if (p.root)
    for (const auto &original : p.root->programs) {
      const auto acquisition =
          a.current_parser() ? a.parser->program_state(original->subject) : state.events;
      for (auto &program : programs->programs)
        if (mmt::context_matches(program.source.value.mmt.context,
                                 original->subject.source.context) &&
            program.source.value.mmt.packet_id == original->subject.source.packet_id &&
            program.subject.value.mmt.service_id == original->subject.service_id)
          program.acquisition = acquisition;
    }
  out->roster = std::move(programs);
  v.programs = out->roster->programs.data();
  v.program_count = out->roster->programs.size();
  v.service_details = p.descriptions.data();
  v.service_details_count = p.descriptions.size();
  v.acquisition = summary();
  out->mmt_evidence = p.evidence;
  out->mmt_evidence.observation = a.observation;
  out->mmt_evidence.revision = a.root ? a.root->revision : 0;
  out->mmt_evidence.routes = state.route_evidence;
  out->mmt_evidence.ntp = state.ntp_evidence;
  out->mmt_evidence.mpt = state.mpt_evidence;
  v.raw_sections = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
  v.published_services = {
      p.descriptions.empty() ? KIRINO_ACQUISITION_UNOBSERVED : KIRINO_ACQUISITION_AVAILABLE, 0};
  v.published_events = {
      p.programs.empty() ? KIRINO_ACQUISITION_UNOBSERVED : KIRINO_ACQUISITION_AVAILABLE, 0};
  v.inventory_state = quality(v.acquisition.inventory);
  v.components_state = quality(v.acquisition.components);
  v.sdt_state = quality(state.services);
  v.eit_state = quality(state.events);
  v.time_state = quality(state.clock);
  if (a.root && a.root->time_tables.size() == 1)
    v.broadcast_time = {a.root->time_tables.front()->unix_ms, 1000, 0, true};
  v.input_bytes = a.input_bytes;
  v.invalid_sections = a.previous_invalid + a.parser->diagnostics().malformed;
  v.retained_bytes = a.budget->retained->usage().bytes;
  v.finished = a.ended();
  v.terminal_status = a.terminal;
  return out.release();
}
} // namespace kirino::analysis
