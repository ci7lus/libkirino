// SPDX-License-Identifier: MPL-2.0
#include "sample.hpp"
#include "api/status_boundary.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <limits>
#include <mutex>
#include <tuple>

namespace kirino::mmt {
bool SourceTiming::operator==(const SourceTiming &other) const {
  const auto scalar = [](const SourceTiming &v) {
    return std::tie(v.ntp, v.pts_offset, v.dts_offset, v.timescale, v.access_unit_index,
                    v.leap_indicator, v.applied_leap_correction, v.timestamp_receipt,
                    v.extended_timestamp_receipt, v.sample_number, v.index_from_sample_number,
                    v.mpu_head, v.ordinal_qualified, v.initial_media_head, v.declaration_limited);
  };
  if (scalar(*this) != scalar(other) || bool(declaration) != bool(other.declaration))
    return false;
  return !declaration ||
         (declaration->value == other.declaration->value &&
          declaration->timestamp_receipt == other.declaration->timestamp_receipt &&
          declaration->extended_timestamp_receipt == other.declaration->extended_timestamp_receipt);
}

namespace {
using kirino::api::Error;

Limits normalize(Limits value) {
  const Limits defaults;
  for (auto member : {&Limits::parser, &Limits::catalog, &Limits::samples, &Limits::index,
                      &Limits::raw, &Limits::captions, &Limits::caller_retention}) {
    if (!(value.*member).bytes)
      (value.*member).bytes = (defaults.*member).bytes;
    if (!(value.*member).objects)
      (value.*member).objects = (defaults.*member).objects;
  }
  for (auto member :
       {&Limits::max_identity_bytes, &Limits::max_configuration_bytes, &Limits::max_payload_bytes,
        &Limits::max_resource_bytes, &Limits::max_subtitle_resources, &Limits::max_metadata_bytes,
        &Limits::max_channel_positions, &Limits::max_parser_allocations,
        &Limits::max_information_subjects, &Limits::max_information_sections,
        &Limits::max_information_events, &Limits::max_pending_samples})
    if (!(value.*member))
      value.*member = defaults.*member;
  return value;
}

size_t add(size_t &total, size_t bytes) {
  if (bytes > SIZE_MAX - total)
    throw Error{KIRINO_LIMIT};
  total += bytes;
  return total;
}

size_t elements(size_t count, size_t size) {
  if (count > SIZE_MAX / size)
    throw Error{KIRINO_LIMIT};
  return count * size;
}

bool same(KirinoTrackID a, KirinoTrackID b) {
  return a.source.value == b.source.value && a.value == b.value;
}

bool same(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

void admit(const Usage &usage, const ByteLimit &limit, size_t bytes) {
  if (usage.objects >= limit.objects || bytes > limit.bytes - usage.bytes)
    throw Error{KIRINO_LIMIT};
}

void acquire(Usage &usage, size_t bytes) {
  usage.bytes += bytes;
  ++usage.objects;
  usage.peak_bytes = std::max(usage.peak_bytes, usage.bytes);
}

void release(Usage &usage, size_t bytes) {
  usage.bytes -= bytes;
  --usage.objects;
}
} // namespace

struct BudgetState {
  const Limits limits;
  const std::shared_ptr<storage::RetainedBudget> retained;
  mutable std::mutex mutex;
  Usage total;
  std::array<Usage, static_cast<size_t>(StorageKind::count)> groups{};

  BudgetState(const Limits &value, std::shared_ptr<storage::RetainedBudget> parent)
      : limits(normalize(value)),
        retained(parent
                     ? std::move(parent)
                     : std::make_shared<storage::RetainedBudget>(limits.caller_retention.bytes)) {}

  const ByteLimit &limit(StorageKind kind) const {
    switch (kind) {
    case StorageKind::parser:
      return limits.parser;
    case StorageKind::catalog:
      return limits.catalog;
    case StorageKind::sample:
      return limits.samples;
    case StorageKind::index:
      return limits.index;
    case StorageKind::raw:
      return limits.raw;
    case StorageKind::caption:
      return limits.captions;
    case StorageKind::count:
      break;
    }
    throw Error{KIRINO_INVALID_DATA};
  }
};

class Reservation {
public:
  std::shared_ptr<BudgetState> state;
  StorageKind kind;
  size_t bytes, caption_bytes;
  storage::RetainedLease retained;
  bool active = false;

  ~Reservation() {
    if (!active)
      return;
    std::lock_guard lock(state->mutex);
    release(state->total, bytes);
    release(state->groups[static_cast<size_t>(kind)], bytes);
    if (caption_bytes)
      release(state->groups[static_cast<size_t>(StorageKind::caption)], caption_bytes);
  }
};

Budget::Budget(const Limits &limits, std::shared_ptr<storage::RetainedBudget> parent)
    : state_(std::make_shared<BudgetState>(limits, std::move(parent))) {}

const Limits &Budget::limits() const { return state_->limits; }

Usage Budget::usage() const {
  std::lock_guard lock(state_->mutex);
  return state_->total;
}

Usage Budget::usage(StorageKind kind) const {
  (void)state_->limit(kind);
  std::lock_guard lock(state_->mutex);
  return state_->groups[static_cast<size_t>(kind)];
}

size_t Budget::available_bytes(StorageKind kind) const {
  const auto &limit = state_->limit(kind);
  std::lock_guard lock(state_->mutex);
  const auto group = state_->groups[static_cast<size_t>(kind)];
  if (group.objects >= limit.objects || state_->total.objects >= limits().caller_retention.objects)
    return 0;
  return std::min({limit.bytes - group.bytes, limits().caller_retention.bytes - state_->total.bytes,
                   state_->retained->available()});
}

std::shared_ptr<const Reservation> Budget::reserve(StorageKind kind, size_t bytes,
                                                   size_t caption_bytes) {
  return reserve_impl(kind, bytes, caption_bytes);
}

std::shared_ptr<Reservation> Budget::reserve_impl(StorageKind kind, size_t bytes,
                                                  size_t caption_bytes) {
  const auto &limit = state_->limit(kind);
  if (caption_bytes > bytes)
    throw Error{KIRINO_INVALID_DATA};
  if (kind == StorageKind::caption)
    caption_bytes = 0;
  std::lock_guard lock(state_->mutex);
  admit(state_->total, limits().caller_retention, bytes);
  admit(state_->groups[static_cast<size_t>(kind)], limit, bytes);
  if (caption_bytes)
    admit(state_->groups[static_cast<size_t>(StorageKind::caption)], limits().captions,
          caption_bytes);
  storage::RetainedLease retained(state_->retained, bytes);
  auto reservation = std::shared_ptr<Reservation>(
      new Reservation{state_, kind, bytes, caption_bytes, std::move(retained)});
  acquire(state_->total, bytes);
  acquire(state_->groups[static_cast<size_t>(kind)], bytes);
  if (caption_bytes)
    acquire(state_->groups[static_cast<size_t>(StorageKind::caption)], caption_bytes);
  reservation->active = true;
  return reservation;
}

std::shared_ptr<Reservation> Budget::reserve_parser_storage(size_t bytes) {
  return reserve_impl(StorageKind::parser, bytes, 0);
}

void Budget::grow_parser_storage(Reservation &owner, size_t bytes) {
  std::lock_guard lock(state_->mutex);
  if (owner.state != state_ || owner.kind != StorageKind::parser || !owner.active ||
      bytes < owner.bytes)
    throw Error{KIRINO_INVALID_DATA};
  const auto growth = bytes - owner.bytes;
  auto &group = state_->groups[static_cast<size_t>(StorageKind::parser)];
  if (growth > limits().parser.bytes - group.bytes ||
      growth > limits().caller_retention.bytes - state_->total.bytes)
    throw Error{KIRINO_LIMIT};
  owner.retained.resize(bytes);
  owner.bytes = bytes;
  group.bytes += growth;
  state_->total.bytes += growth;
  group.peak_bytes = std::max(group.peak_bytes, group.bytes);
  state_->total.peak_bytes = std::max(state_->total.peak_bytes, state_->total.bytes);
}

void Budget::shrink_parser_storage(Reservation &owner, size_t bytes) noexcept {
  std::lock_guard lock(state_->mutex);
  assert(owner.state == state_ && owner.kind == StorageKind::parser && owner.active);
  assert(bytes <= owner.bytes);
  const auto released = owner.bytes - bytes;
  owner.retained.resize(bytes);
  owner.bytes = bytes;
  state_->groups[static_cast<size_t>(StorageKind::parser)].bytes -= released;
  state_->total.bytes -= released;
}

TrackConfiguration::TrackConfiguration(Data value, std::shared_ptr<const Reservation> reservation)
    : reservation_(std::move(reservation)), data(std::move(value)) {}

size_t TrackConfiguration::storage_bytes() const noexcept { return reservation_->bytes; }

KirinoTrackView TrackConfiguration::track_view() const {
  const auto &d = data.description;
  KirinoTrackView view{};
  view.id = d.track;
  view.service = d.service;
  view.observation = d.observation;
  view.configuration_revision = d.revision;
  view.transport.kind = KIRINO_TRANSPORT_MMT;
  view.transport.value.mmt = {
      context_view(data.transport.service.context),
      {data.transport.service.package.data(), data.transport.service.package.size()},
      {data.transport.asset.data(), data.transport.asset.size()},
      data.packet_id};
  view.codec = d.codec;
  view.kind = d.kind;
  view.framing = d.framing;
  view.caption_format = d.caption_format;
  view.caption_profile = d.caption_profile;
  view.caption_plane = d.caption_plane;
  view.time_base_num = d.time_base_num;
  view.time_base_den = d.time_base_den;
  view.codec_config = data.codec.data();
  view.codec_config_size = data.codec.size();
  return view;
}

bool TrackConfiguration::equivalent(const Data &a, const Data &b) {
  const auto audio = [](const KirinoAudioMetadata &v) {
    return std::tie(v.layout, v.declared_layout, v.channels, v.sample_rate, v.channel_mask,
                    v.evidence, v.has_main_component, v.main_component);
  };
  const auto video = [](const KirinoVideoMetadata &v) {
    return std::tie(v.width, v.height, v.sar_num, v.sar_den, v.color_primaries,
                    v.transfer_characteristics, v.matrix_coefficients, v.color_range,
                    v.dimensions_evidence, v.sar_evidence, v.color_evidence);
  };
  const auto description = [&](const Description &v) {
    return std::tuple(v.codec, v.kind, v.framing, v.time_base_num, v.time_base_den, video(v.video),
                      v.bit_depth, v.chroma, audio(v.audio), v.caption_format, v.caption_profile,
                      v.caption_plane, v.component_tag, v.mmt_audio, v.mmt_asset, v.subtitle);
  };
  return a.transport == b.transport && a.packet_id == b.packet_id &&
         description(a.description) == description(b.description) && a.codec == b.codec &&
         a.channel_positions == b.channel_positions &&
         a.presentation_regions == b.presentation_regions &&
         std::equal(
             a.hdr.begin(), a.hdr.end(), b.hdr.begin(), b.hdr.end(),
             [](const auto &x, const auto &y) { return x.kind == y.kind && x.bytes == y.bytes; }) &&
         std::equal(a.languages.begin(), a.languages.end(), b.languages.begin(), b.languages.end(),
                    [](const auto &x, const auto &y) {
                      return std::equal(std::begin(x.code), std::end(x.code), std::begin(y.code)) &&
                             x.secondary == y.secondary && x.audio_type == y.audio_type;
                    });
}

KirinoStatus
TrackConfiguration::copy_for_index(Budget &budget,
                                   std::shared_ptr<const TrackConfiguration> &out) const {
  out.reset();
  return api::boundary([&] {
    auto reservation = budget.reserve(StorageKind::index, storage_bytes());
    out = std::shared_ptr<const TrackConfiguration>(
        new TrackConfiguration(data, std::move(reservation)));
    return KIRINO_OK;
  });
}

KirinoStatus TrackConfiguration::copy(const View &view, Budget &budget,
                                      std::shared_ptr<const TrackConfiguration> &out) {
  const auto borrowed_input_owner = std::move(out);
  const auto &d = view.description;
  const auto source = d.observation.source.value;
  if (!source || !d.observation.acquisition_epoch || !d.track.value || !d.service.value ||
      d.track.source.value != source || d.service.source.value != source || !d.revision ||
      d.time_base_num <= 0 || d.time_base_den <= 0 || view.package.empty() || view.asset.empty())
    return KIRINO_INVALID_DATA;
  const bool video = d.kind == KIRINO_MEDIA_VIDEO && d.codec == KIRINO_CODEC_HEVC &&
                     d.framing == KIRINO_PAYLOAD_ANNEX_B;
  const bool audio = d.kind == KIRINO_MEDIA_AUDIO && d.codec == KIRINO_CODEC_AAC_LATM &&
                     d.framing == KIRINO_PAYLOAD_AAC_LATM_LOAS;
  const bool caption = d.kind == KIRINO_MEDIA_CAPTION && d.codec == KIRINO_CODEC_B62 &&
                       d.framing == KIRINO_PAYLOAD_B62_NATIVE;
  if (!video && !audio && !caption)
    return KIRINO_UNSUPPORTED;
  if (d.caption_profile != KIRINO_CAPTION_PROFILE_UNKNOWN ||
      (caption ? d.caption_format != KIRINO_CAPTION_FORMAT_B62
               : d.caption_format != KIRINO_CAPTION_FORMAT_UNKNOWN))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto &limits = budget.limits();
    size_t identities = view.package.size();
    add(identities, view.asset.size());
    if (identities > limits.max_identity_bytes ||
        view.codec.size() > limits.max_configuration_bytes ||
        view.channel_positions.size() > limits.max_channel_positions)
      return KIRINO_LIMIT;
    size_t metadata = elements(view.hdr.size(), sizeof(HDRMetadata));
    add(metadata, elements(view.channel_positions.size(), sizeof(KirinoAudioChannel)));
    add(metadata, elements(view.languages.size(), sizeof(KirinoLanguageView)));
    add(metadata, elements(view.presentation_regions.size(), sizeof(PresentationRegion)));
    if (metadata > limits.max_metadata_bytes)
      return KIRINO_LIMIT;
    for (const auto &hdr : view.hdr) {
      add(metadata, hdr.bytes.size());
      if (metadata > limits.max_metadata_bytes)
        return KIRINO_LIMIT;
    }
    size_t bytes = sizeof(TrackConfiguration) + 256;
    add(bytes, identities);
    add(bytes, view.codec.size());
    add(bytes, metadata);
    auto reservation = budget.reserve(StorageKind::catalog, bytes, caption ? bytes : 0);
    Data data{};
    data.description = d;
    data.transport.service.context = view.context;
    data.transport.service.package.assign(view.package.begin(), view.package.end());
    data.transport.asset.assign(view.asset.begin(), view.asset.end());
    data.packet_id = view.packet_id;
    data.codec.assign(view.codec.begin(), view.codec.end());
    data.channel_positions.assign(view.channel_positions.begin(), view.channel_positions.end());
    data.languages.assign(view.languages.begin(), view.languages.end());
    data.presentation_regions.assign(view.presentation_regions.begin(),
                                     view.presentation_regions.end());
    data.hdr.reserve(view.hdr.size());
    for (const auto &hdr : view.hdr)
      data.hdr.push_back({hdr.kind, {hdr.bytes.begin(), hdr.bytes.end()}});
    out = std::shared_ptr<const TrackConfiguration>(
        new TrackConfiguration(std::move(data), std::move(reservation)));
    return KIRINO_OK;
  });
}

Sample::Sample(Header value, std::shared_ptr<const TrackConfiguration> config,
               std::vector<uint8_t> bytes, std::vector<SubtitleResource> sidecars,
               std::shared_ptr<const Reservation> reservation)
    : reservation_(std::move(reservation)), header(std::move(value)),
      configuration(std::move(config)), payload(std::move(bytes)), resources(std::move(sidecars)) {}

size_t Sample::storage_bytes() const noexcept { return reservation_->bytes; }

Sample::StorageCost Sample::storage_cost(size_t payload_bytes, size_t resource_count,
                                         size_t resource_bytes) {
  add(resource_bytes, elements(resource_count, sizeof(SubtitleResource)));
  size_t bytes = sizeof(Sample) + 256;
  add(bytes, payload_bytes);
  add(bytes, resource_bytes);
  return {bytes, resource_bytes};
}

KirinoStatus Sample::copy(Header header, std::shared_ptr<const TrackConfiguration> configuration,
                          BodyView body, Budget &budget, std::shared_ptr<const Sample> &out) {
  const auto borrowed_input_owner = std::move(out);
  if (!configuration || configuration->reservation_->state != budget.state_)
    return KIRINO_INVALID_DATA;
  const auto &d = configuration->data.description;
  if (!same(header.track, d.track) || header.configuration_revision != d.revision ||
      header.observation.source.value != d.observation.source.value ||
      !header.observation.acquisition_epoch)
    return KIRINO_INVALID_DATA;
  if (!same(header.observation, d.observation))
    return KIRINO_CANCELLED;
  for (const auto &time : {header.pts, header.dts, header.duration})
    if (time.valid && (time.timescale <= 0 || time.epoch != header.epoch))
      return KIRINO_INVALID_DATA;
  for (const auto &time : {header.source_ntp, header.subtitle_reference_start_pts})
    if (time && (!time->valid || time->timescale <= 0 || time->epoch != header.epoch))
      return KIRINO_INVALID_DATA;
  if ((header.duration.valid && header.duration.value < 0) ||
      (header.input_range && header.input_range->begin >= header.input_range->end))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto &limits = budget.limits();
    if (body.payload.size() > limits.max_payload_bytes ||
        body.resources.size() > limits.max_subtitle_resources)
      return KIRINO_LIMIT;
    if (body.payload.empty() && body.resources.empty())
      return KIRINO_INVALID_DATA;
    size_t resource_bytes = 0;
    for (const auto &resource : body.resources) {
      if (resource.bytes.size() > limits.max_resource_bytes)
        return KIRINO_LIMIT;
      add(resource_bytes, resource.bytes.size());
    }
    const auto cost = storage_cost(body.payload.size(), body.resources.size(), resource_bytes);
    const auto caption_bytes = d.kind == KIRINO_MEDIA_CAPTION ? cost.bytes : cost.resource_bytes;
    auto reservation = budget.reserve(StorageKind::sample, cost.bytes, caption_bytes);
    std::vector<uint8_t> payload(body.payload.begin(), body.payload.end());
    std::vector<SubtitleResource> resources;
    resources.reserve(body.resources.size());
    for (const auto &resource : body.resources)
      resources.push_back({resource.subsample_number,
                           resource.data_type,
                           {resource.bytes.begin(), resource.bytes.end()}});
    out = std::shared_ptr<const Sample>(new Sample(std::move(header), std::move(configuration),
                                                   std::move(payload), std::move(resources),
                                                   std::move(reservation)));
    return KIRINO_OK;
  });
}

KirinoStatus SampleClockInput::retain(const Sample &sample, Budget &budget, SampleClockInput &out) {
  out = {};
  return api::boundary([&] {
    SampleClockInput value;
    value.reservation = budget.reserve(StorageKind::index, sizeof(SampleClockInput) + 256);
    const auto status = sample.configuration->copy_for_index(budget, value.configuration);
    if (status != KIRINO_OK)
      return status;
    value.header = sample.header;
    out = std::move(value);
    return KIRINO_OK;
  });
}
} // namespace kirino::mmt
