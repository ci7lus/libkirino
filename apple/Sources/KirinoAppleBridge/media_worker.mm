// SPDX-License-Identifier: MPL-2.0
#include "KirinoMediaWorker.h"
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "bwdif_input.hpp"
#include "codec_recovery.hpp"
#include "decode/video_budget.hpp"
#include "deinterlace/kirino_deinterlace.h"
#include "deinterlace/planar.hpp"
#include "demux/demux_internal.hpp"
#include "inverse_telecine.hpp"
#include "limit_detail.hpp"
#include "si/si_internal.hpp"
#include "timing/clock_map.hpp"
#include "timing/seek_rate.hpp"
#import <Foundation/Foundation.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

template <class T, auto Release> using Owned = std::unique_ptr<T, decltype(Release)>;
using Packet = Owned<KirinoPacket, kirino_packet_release>;
using Frame = Owned<KirinoFrame, kirino_frame_release>;

struct KirinoAppleMedia {
  std::atomic<unsigned> references{1};
  KirinoAppleMediaView view{};
  std::shared_ptr<const KirinoClockEvidence> clock;
  CMSampleBufferRef sample = nullptr;

  ~KirinoAppleMedia() {
    if (sample)
      CFRelease(sample);
  }
};

using Media = Owned<KirinoAppleMedia, kirino_apple_media_release>;

static size_t packet_cost(const KirinoPacket *packet) {
  if (packet->mmt_sample) {
    const auto &sample = *packet->mmt_sample;
    size_t cost = kirino::demux::mmt_packet_storage_bytes;
    for (const auto bytes : {sample.storage_bytes(), sample.configuration->storage_bytes()}) {
      if (bytes > SIZE_MAX - cost)
        return SIZE_MAX;
      cost += bytes;
    }
    return cost;
  }
  size_t cost = sizeof(KirinoPacket) + sizeof(AVPacket) + 64;
  auto add = [&](size_t bytes) {
    if (bytes > SIZE_MAX - cost)
      return false;
    cost += bytes;
    return true;
  };
  if (packet->run && !add(packet->run->owned_bytes))
    return SIZE_MAX;
  if (!add(packet->view.payload_size))
    return SIZE_MAX;
  if (packet->native) {
    for (int n = 0; n < packet->native->side_data_elems; ++n)
      if (!add(sizeof(AVPacketSideData)) || !add(packet->native->side_data[n].size))
        return SIZE_MAX;
  }
  return cost;
}

struct DecoderSlot {
  Frame conversion_pending{nullptr, kirino_frame_release};
  std::unique_ptr<kirino::apple::InverseTelecine> telecine;

  bool pending_conversion() const { return conversion_pending || (telecine && !telecine->empty()); }

  // Partial cycles still need input. A complete picture waiting for output
  // capacity must be retried before reading another video packet.
  bool conversion_ready() const { return conversion_pending || (telecine && telecine->ready()); }

  Owned<KirinoDecoder, kirino_decoder_destroy> decoder{nullptr, kirino_decoder_destroy};
  std::deque<Packet> packets;
  size_t packet_bytes = 0;
  Media ready{nullptr, kirino_apple_media_release};
  uint64_t sequence = 0;
  KirinoTrackID id{};
  KirinoTrackID public_id{};
  uint64_t media_revision = 0;
  KirinoAppleVideoProcessing video_processing = KIRINO_APPLE_VIDEO_PROCESSING_NONE;
  CMTime minimum_time = kCMTimeInvalid;
  uint64_t alignment_offset = 0, replay_bytes = 0;
  std::chrono::steady_clock::time_point alignment_started{};
  bool needs_random_access = false;
  bool recovering = false, recovery_limited = false;
  bool needs_positioned_provenance = false;
  int64_t minimum_offset = -1;
  uint64_t membership_offset = 0;
  bool has_start = false;
  KirinoMediaKind kind;
  KirinoCodec codec;
  int32_t time_base_num, time_base_den;
  kirino::apple::CodecRecovery codec_recovery;
  bool ended = false;
  uint64_t run_id = 0;
  bool input_closed = false;
  int64_t successor_offset = -1;
  KirinoTrackView definition{};
  std::vector<uint8_t> configuration;
};

struct PipelineReplacement {
  Owned<KirinoCatalog, kirino_catalog_release> catalog{nullptr, kirino_catalog_release};
  std::vector<DecoderSlot> decoders;
  Packet first{nullptr, kirino_packet_release};
  std::vector<KirinoTrackID> preserved;
  bool video_changed = false;
  bool preserve_absent_audio = false, preserve_absent_video = false;
  KirinoSelectionResult audio_result{}, video_result{};
};

static bool operator==(KirinoTrackID a, KirinoTrackID b) {
  return a.source.value == b.source.value && a.value == b.value;
}

static bool same_identity(KirinoServiceID a, KirinoServiceID b) {
  return a.source.value == b.source.value && a.value == b.value;
}

static bool same_identity(KirinoTrackID a, KirinoTrackID b) {
  return a.source.value == b.source.value && a.value == b.value;
}

static const KirinoMediaTrackView *common_track(const KirinoMediaCatalogView &common,
                                                KirinoTrackID id) {
  for (size_t i = 0; i < common.track_count; ++i)
    if (same_identity(common.tracks[i].id, id))
      return &common.tracks[i];
  return nullptr;
}

static const KirinoTrackView *choose_track(const KirinoCatalogView &catalog,
                                           const KirinoMediaCatalogView &common,
                                           const KirinoAudioSelectionCommand &command,
                                           KirinoMediaKind kind, KirinoSelectionResult &result) {
  result.source = common.source;
  result.requested_revision = result.applied_revision = command.revision;
  result.applied_track = {};
  result.state = command.mode == KIRINO_SELECT_DISABLED ? KIRINO_SELECTION_DISABLED
                                                        : KIRINO_SELECTION_UNAVAILABLE;
  result.reason = command.mode == KIRINO_SELECT_UNAVAILABLE ? command.unavailable_reason
                  : command.mode == KIRINO_SELECT_DISABLED  ? KIRINO_SELECTION_NO_REASON
                                                            : KIRINO_SELECTION_TRACK_MISSING;
  if (command.mode == KIRINO_SELECT_DISABLED || command.mode == KIRINO_SELECT_UNAVAILABLE)
    return nullptr;
  const KirinoTrackView *chosen = nullptr;
  for (size_t i = 0; i < catalog.track_count; ++i) {
    const auto &track = catalog.tracks[i];
    if (!same_identity(track.service, catalog.selected_service) || track.kind != kind)
      continue;
    auto id = track.id;
    auto metadata = common_track(common, id);
    if (command.mode == KIRINO_SELECT_SPECIFIED && !same_identity(command.track, id))
      continue;
    if (!metadata ||
        (kind == KIRINO_MEDIA_AUDIO
             ? track.codec != KIRINO_CODEC_AAC && track.codec != KIRINO_CODEC_AAC_LATM
             : track.codec != KIRINO_CODEC_MPEG2VIDEO && track.codec != KIRINO_CODEC_H264 &&
                   track.codec != KIRINO_CODEC_HEVC) ||
        metadata->decode.state == KIRINO_CAPABILITY_UNSUPPORTED) {
      if (command.mode == KIRINO_SELECT_SPECIFIED)
        result.reason = KIRINO_SELECTION_UNSUPPORTED;
      continue;
    }
    if (!chosen)
      chosen = &track;
    if (kind == KIRINO_MEDIA_AUDIO && metadata->audio.has_main_component &&
        metadata->audio.main_component) {
      chosen = &track;
      break;
    }
  }
  if (chosen) {
    result.applied_track = chosen->id;
    result.state = KIRINO_SELECTION_AVAILABLE;
    result.reason = KIRINO_SELECTION_NO_REASON;
  }
  return chosen;
}

static void decoder_selection_failure(KirinoSelectionResult &result, KirinoStatus status,
                                      KirinoDecodeFailure failure = {}) {
  result.state = KIRINO_SELECTION_UNAVAILABLE;
  result.reason = status == KIRINO_AGAIN || status == KIRINO_END
                      ? KIRINO_SELECTION_DECODER_CONFIGURATION
                      : KIRINO_SELECTION_DECODER_FAILURE;
  result.applied_track = {};
  result.decoder_status = status;
  result.decoder_failure = failure;
}

static bool create_slot(const KirinoTrackView &track, const KirinoMediaCatalogView &common,
                        KirinoDecodeConfig config, uint64_t revision, DecoderSlot &slot,
                        KirinoSelectionResult &result) {
  auto identity = track.id;
  auto metadata = common_track(common, identity);
  if (!identity.value || !metadata) {
    decoder_selection_failure(result, KIRINO_INVALID_DATA);
    return false;
  }
  if (metadata->observed_offset > uint64_t(INT64_MAX)) {
    decoder_selection_failure(result, KIRINO_LIMIT);
    return false;
  }
  KirinoDecoder *decoder = nullptr;
  KirinoDecodeFailure failure{};
  auto status = kirino_decoder_create(&track, &config, &decoder, &failure);
  if (status != KIRINO_OK)
    decoder_selection_failure(result, status, failure);
  if (status != KIRINO_OK && status != KIRINO_AGAIN)
    return false;
  if (status == KIRINO_AGAIN)
    result.state = KIRINO_SELECTION_PENDING;
  slot.decoder.reset(decoder);
  slot.id = track.id;
  slot.public_id = identity;
  slot.minimum_offset = int64_t(metadata->observed_offset);
  slot.membership_offset = metadata->observed_offset;
  slot.media_revision = revision;
  slot.kind = track.kind;
  slot.codec = track.codec;
  slot.time_base_num = track.time_base_num;
  slot.time_base_den = track.time_base_den;
  return true;
}

static KirinoStatus
make_decoders(const KirinoCatalogView &catalog, const KirinoMediaCatalogView &common,
              KirinoDecodeConfig config, const KirinoAudioSelectionCommand &audio,
              uint64_t audio_revision, KirinoSelectionResult &audio_result,
              const KirinoAudioSelectionCommand &video, uint64_t video_revision,
              KirinoSelectionResult &video_result, const std::vector<DecoderSlot> &previous,
              std::vector<DecoderSlot> &out, std::vector<KirinoTrackID> *preserved = nullptr,
              bool preserve_absent_audio = false, bool preserve_absent_video = false) {
  config.epoch = catalog.epoch;
  config.aac_selection = audio.dual_mono;
  for (auto kind : {KIRINO_MEDIA_VIDEO, KIRINO_MEDIA_AUDIO}) {
    auto old = std::find_if(previous.begin(), previous.end(),
                            [=](const auto &slot) { return slot.kind == kind; });
    auto &result = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
    const auto &command = kind == KIRINO_MEDIA_AUDIO ? audio : video;
    const auto media_revision = kind == KIRINO_MEDIA_AUDIO ? audio_revision : video_revision;
    auto chosen = choose_track(catalog, common, command, kind, result);
    if (old == previous.end() &&
        (kind == KIRINO_MEDIA_AUDIO ? preserve_absent_audio : preserve_absent_video))
      continue;
    if (!chosen)
      continue;
    const auto identity = chosen->id;
    if (preserved && old != previous.end() && old->id == chosen->id &&
        same_identity(old->public_id, identity) && old->codec == chosen->codec &&
        old->time_base_num == chosen->time_base_num &&
        old->time_base_den == chosen->time_base_den) {
      preserved->push_back(old->id);
      continue;
    }
    DecoderSlot slot;
    if (create_slot(*chosen, common, config, media_revision, slot, result))
      out.push_back(std::move(slot));
  }
  return KIRINO_OK;
}

static bool same_selected_track(const KirinoCatalogView &before,
                                const KirinoMediaCatalogView &before_common,
                                const KirinoCatalogView &after,
                                const KirinoMediaCatalogView &after_common,
                                const KirinoAudioSelectionCommand &command, KirinoMediaKind kind) {
  if (!same_identity(before.selected_service, after.selected_service) ||
      before_common.source.value != after_common.source.value)
    return false;
  KirinoSelectionResult ignored{};
  auto *a = choose_track(before, before_common, command, kind, ignored);
  auto *b = choose_track(after, after_common, command, kind, ignored);
  if (!a || !b)
    return a == b;
  return same_identity(a->id, b->id) && a->codec == b->codec &&
         a->time_base_num == b->time_base_num && a->time_base_den == b->time_base_den &&
         a->codec_config_size == b->codec_config_size &&
         (!a->codec_config_size ||
          std::memcmp(a->codec_config, b->codec_config, a->codec_config_size) == 0) &&
         same_identity(a->id, b->id);
}

static KirinoStatus kd_status(KDStatus status) {
  switch (status) {
  case KD_OK:
    return KIRINO_OK;
  case KD_AGAIN:
    return KIRINO_AGAIN;
  case KD_END:
    return KIRINO_END;
  case KD_UNSUPPORTED:
    return KIRINO_UNSUPPORTED;
  case KD_INVALID:
    return KIRINO_INVALID_DATA;
  case KD_LIMIT:
    return KIRINO_LIMIT;
  case KD_FAILED:
    return KIRINO_IO_ERROR;
  }
  return KIRINO_IO_ERROR;
}

static std::optional<KDMethod> kd_method(KirinoAppleDeinterlace mode) {
  std::optional<KDAlgorithm> algorithm;
  std::optional<KDOutputRate> rate;
  switch (mode.algorithm) {
  case KIRINO_APPLE_DEINTERLACE_YADIF:
    algorithm = KD_ALGORITHM_YADIF;
    break;
  case KIRINO_APPLE_DEINTERLACE_BWDIF:
    algorithm = KD_ALGORITHM_BWDIF;
    break;
  }
  switch (mode.output) {
  case KIRINO_APPLE_DEINTERLACE_PER_FIELD:
    rate = KD_OUTPUT_PER_FIELD;
    break;
  case KIRINO_APPLE_DEINTERLACE_PER_FRAME:
    rate = KD_OUTPUT_PER_FRAME;
  }
  if (!algorithm || !rate)
    return std::nullopt;
  return KDMethod{*algorithm, *rate};
}

struct VideoInterval {
  CMTime start, end;
  KirinoTrackID track;
  uint64_t format;
  KirinoTrackID identity;
  uint64_t revision;
  std::shared_ptr<const KirinoClockEvidence> clock;
  uint64_t frame_serial;
  uint8_t output_index;
  KirinoSourcePosition source_position;
};

struct MeteredSource {
  KirinoSource original{};
  uint64_t limit = 0, bytes = 0, total = 0;
  KirinoAppleLimitDetail exceeded{};

  KirinoSource callbacks() {
    return {this,
            [](void *p) {
              auto &s = *static_cast<MeteredSource *>(p);
              return s.original.info(s.original.context);
            },
            [](void *p, uint8_t *data, size_t size) {
              auto &s = *static_cast<MeteredSource *>(p);
              if (s.limit && s.bytes >= s.limit)
                return KirinoReadResult{kirino::apple::exceed(s.exceeded, KIRINO_APPLE_BUDGET_INPUT,
                                                              KIRINO_MEDIA_UNKNOWN, s.limit,
                                                              s.bytes, size,
                                                              KIRINO_APPLE_INPUT_LIMIT_BYTES),
                                        0, 0};
              if (s.limit)
                size = static_cast<size_t>(std::min<uint64_t>(size, s.limit - s.bytes));
              auto result = s.original.read(s.original.context, data, size);
              if (result.count > size)
                return KirinoReadResult{KIRINO_INVALID_DATA, 0, 0};
              if (result.count > UINT64_MAX - s.total)
                return KirinoReadResult{
                    kirino::apple::exceed(s.exceeded, KIRINO_APPLE_BUDGET_COUNTER,
                                          KIRINO_MEDIA_UNKNOWN, UINT64_MAX, s.total, result.count,
                                          KIRINO_APPLE_COUNTER_INPUT_BYTES),
                    0, 0};
              s.total += result.count;
              if (s.limit)
                s.bytes += result.count;
              return result;
            },
            [](void *p, int64_t offset, KirinoSeekWhence whence) {
              auto &s = *static_cast<MeteredSource *>(p);
              return s.original.seek(s.original.context, offset, whence);
            },
            [](void *p) {
              auto &s = *static_cast<MeteredSource *>(p);
              s.original.cancel(s.original.context);
            },
            [](void *p) {
              auto &s = *static_cast<MeteredSource *>(p);
              s.original.retain(s.original.context);
            },
            [](void *p) {
              auto &s = *static_cast<MeteredSource *>(p);
              s.original.release(s.original.context);
            }};
  }
};

struct InitializationCompletion {
  void *context;
  void (*callback)(void *);

  explicit InitializationCompletion(const KirinoAppleWorkerConfig &config)
      : context(config.initialization_context), callback(config.initialization_complete) {}

  InitializationCompletion(InitializationCompletion &&other) noexcept
      : context(other.context), callback(std::exchange(other.callback, nullptr)) {}

  ~InitializationCompletion() { complete(); }

  void complete() {
    if (auto finish = std::exchange(callback, nullptr))
      finish(context);
  }
};

struct KirinoAppleOpenInput {
  MeteredSource meter;
  KirinoAppleWorkerConfig config;
  Owned<KirinoCaptionBudget, kirino_caption_budget_release> caption{nullptr,
                                                                    kirino_caption_budget_release};
  Owned<KirinoVideoBudget, kirino_video_budget_release> video_budget{nullptr,
                                                                     kirino_video_budget_release};
  Owned<KirinoRecordingOrigin, kirino_recording_origin_release> origin{
      nullptr, kirino_recording_origin_release};
  std::optional<KirinoDVRClockBinding> dvr;
  Owned<KirinoInput, kirino_input_release> input{nullptr, kirino_input_release};
  std::optional<uint64_t> byte_target;
  std::chrono::steady_clock::time_point deadline;
  InitializationCompletion completion;

  KirinoAppleOpenInput(const KirinoSource &source, KirinoAppleWorkerConfig request,
                       InitializationCompletion &&finish)
      : config(request), completion(std::move(finish)) {
    config.open_result = nullptr;
    config.failure_result = nullptr;
    if (!config.demux.max_prepare_bytes)
      config.demux.max_prepare_bytes = kirino::demux::default_prepare_bytes;
    if (!config.demux.max_prepare_milliseconds)
      config.demux.max_prepare_milliseconds = kirino::demux::default_prepare_milliseconds;
    deadline = std::chrono::steady_clock::now() +
               std::chrono::milliseconds(config.demux.max_prepare_milliseconds);
    meter.original = source;
    meter.limit = config.demux.max_prepare_bytes;
    if (config.caption_budget) {
      kirino_caption_budget_retain(config.caption_budget);
      caption.reset(config.caption_budget);
    }
    if (config.video_budget) {
      kirino_video_budget_retain(config.video_budget);
      video_budget.reset(config.video_budget);
    } else {
      KirinoVideoBudget *budget = nullptr;
      auto status = kirino_video_budget_create(nullptr, &budget);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      video_budget.reset(budget);
      config.video_budget = budget;
    }
    config.decode.video_budget = config.video_budget;
    if (config.demux.recording_origin) {
      auto *value = const_cast<KirinoRecordingOrigin *>(config.demux.recording_origin);
      kirino_recording_origin_retain(value);
      origin.reset(value);
    }
    if (config.demux.dvr_clock) {
      dvr = *config.demux.dvr_clock;
      config.demux.dvr_clock = &*dvr;
    }
  }

  ~KirinoAppleOpenInput() { completion.complete(); }

  uint32_t remaining() const {
    const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - std::chrono::steady_clock::now())
                           .count();
    return value > 0 ? static_cast<uint32_t>(value) : 0;
  }

  KirinoStatus preparation_status() const {
    const auto status = input->reader.status();
    if (status != KIRINO_OK && status != KIRINO_END)
      return status;
    if (input->reader.limit_reason() == kirino::ReadLimit::deadline || !remaining())
      return KIRINO_LIMIT;
    return KIRINO_OK;
  }

  bool deadline_expired() const {
    return input->reader.limit_reason() == kirino::ReadLimit::deadline || !remaining();
  }

  KirinoStatus arm_deadline() {
    const auto time = remaining();
    if (!time)
      return KIRINO_LIMIT;
    input->reader.begin(UINT64_MAX, UINT64_MAX, time);
    return KIRINO_OK;
  }
};

extern "C" KirinoStatus kirino_apple_open_input(const KirinoSource *source,
                                                KirinoSourceIdentity *identity,
                                                const KirinoAppleWorkerConfig *request,
                                                KirinoAppleOpenInput **out,
                                                KirinoDemuxOpenInfo *report) {
  if (out)
    *out = nullptr;
  KirinoDemuxOpenInfo evidence{};
  if (identity)
    evidence.input.source = kirino_source_identity_id(identity);
  if (report)
    *report = evidence;
  const auto config = request ? *request : KirinoAppleWorkerConfig{};
  InitializationCompletion completion(config);
  return kirino::api::boundary([&] {
    if (!out || !identity || !source || !source->info || !source->read || !source->seek ||
        !source->cancel || !source->retain || !source->release)
      return KIRINO_INVALID_DATA;
    if (config.demux.observer || config.time_probe_source || config.time_probe.observer)
      return KIRINO_INVALID_DATA;
    const auto selection = kirino::selection::parse(config.demux.selection);
    evidence.selection = {{KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE},
                          {},
                          {evidence.input.source, 0}};
    struct Report {
      KirinoDemuxOpenInfo *out;
      KirinoDemuxOpenInfo &value;
      ~Report() {
        if (out)
          *out = value;
      }
    } publish{report, evidence};
    if (const auto *canonical = std::get_if<kirino::selection::Canonical>(&selection)) {
      if (canonical->value.source.value != identity->id.value)
        return KIRINO_SOURCE_CHANGED;
      if (identity->catalog->service_transport(canonical->value) == KIRINO_TRANSPORT_UNKNOWN) {
        evidence.selection.acquisition = {KIRINO_ACQUISITION_STALE, 0};
        return KIRINO_UNSUPPORTED;
      }
    }
    if (config.start_mode != KIRINO_APPLE_START_NORMAL &&
        config.start_mode != KIRINO_APPLE_START_RECORDING_SEEK &&
        config.start_mode != KIRINO_APPLE_START_POSITIONED_DVR)
      return KIRINO_INVALID_DATA;
    if (config.start_mode == KIRINO_APPLE_START_POSITIONED_DVR && !config.demux.dvr_clock)
      return KIRINO_INVALID_DATA;
    auto prepared = std::make_unique<KirinoAppleOpenInput>(*source, config, std::move(completion));
    auto metered = prepared->meter.callbacks();
    KirinoInputConfig probe{};
    probe.identity = identity;
    probe.max_probe_bytes =
        std::min(prepared->config.demux.max_prepare_bytes, kirino::input_probe_mmt_context_bytes);
    probe.max_retained_bytes = static_cast<size_t>(probe.max_probe_bytes);
    probe.max_probe_milliseconds = prepared->remaining();
    probe.wait_for_mmt_context = true;
    if (!probe.max_probe_milliseconds)
      return KIRINO_LIMIT;
    KirinoInput *created = nullptr;
    auto status = kirino_input_create(&metered, &probe, &created);
    if (status != KIRINO_OK)
      return status;
    prepared->input.reset(created);
    status = prepared->arm_deadline();
    if (status != KIRINO_OK) {
      evidence.input.end_reason = KIRINO_INPUT_END_DEADLINE;
      return status;
    }
    if (config.initialize_at_byte_seek && config.start_mode == KIRINO_APPLE_START_RECORDING_SEEK &&
        config.seek_target.kind == KIRINO_APPLE_SEEK_PHYSICAL_BYTE) {
      const auto info = metered.info(metered.context);
      const auto target = config.seek_target.physical_byte;
      if (!info.finite || !info.seekable || !info.length_known)
        return KIRINO_UNSUPPORTED;
      if (!info.length || target >= info.length || info.length > uint64_t(INT64_MAX))
        return KIRINO_INVALID_DATA;
      const auto recovery =
          config.demux.max_recovery_bytes ? config.demux.max_recovery_bytes : 8 * 1024 * 1024;
      const auto begin = kirino::demux::byte_seek_begin(target, recovery);
      const auto positioned = created->reader.seek(int64_t(begin), KIRINO_SEEK_SET);
      const auto state = prepared->preparation_status();
      if (state != KIRINO_OK) {
        if (state == KIRINO_LIMIT && prepared->deadline_expired())
          evidence.input.end_reason = KIRINO_INPUT_END_DEADLINE;
        return state;
      }
      if (positioned.status != KIRINO_OK)
        return positioned.status;
      if (positioned.actual_offset != int64_t(begin))
        return KIRINO_IO_ERROR;
      prepared->byte_target = target;
    }
    created->reader.end();
    created->config.max_probe_milliseconds = prepared->remaining();
    if (!created->config.max_probe_milliseconds) {
      evidence.input.end_reason = KIRINO_INPUT_END_DEADLINE;
      return KIRINO_LIMIT;
    }
    status = kirino_input_probe(created);
    kirino_input_info(created, &evidence.input);
    if (status != KIRINO_OK)
      return status == KIRINO_END && evidence.input.observed_bytes ? KIRINO_UNSUPPORTED : status;
    if (kirino_demux_input_support(&evidence.input) != KIRINO_DEMUX_INPUT_SUPPORTED)
      return KIRINO_UNSUPPORTED;
    const auto transport =
        evidence.input.inner == KIRINO_INNER_TS ? KIRINO_TRANSPORT_TS : KIRINO_TRANSPORT_MMT;
    if ((std::holds_alternative<kirino::selection::TSSid>(selection) &&
         transport != KIRINO_TRANSPORT_TS) ||
        (std::holds_alternative<kirino::selection::Canonical>(selection) &&
         identity->catalog->service_transport(
             std::get<kirino::selection::Canonical>(selection).value) != transport)) {
      evidence.selection.acquisition = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
      return KIRINO_UNSUPPORTED;
    }
    status = prepared->arm_deadline();
    if (status != KIRINO_OK) {
      evidence.input.end_reason = KIRINO_INPUT_END_DEADLINE;
      return status;
    }
    *out = prepared.release();
    return KIRINO_OK;
  });
}

extern "C" size_t kirino_apple_input_probe_bytes(void) {
  return kirino::input_probe_mmt_context_bytes;
}

extern "C" void kirino_apple_open_input_info(const KirinoAppleOpenInput *input,
                                             KirinoAppleOpenInputInfo *out) {
  if (!out)
    return;
  *out = {};
  if (!input)
    return;
  kirino_input_info(input->input.get(), &out->input);
  out->input_bytes = input->meter.total;
  out->remaining_prepare_milliseconds = input->remaining();
}

extern "C" void kirino_apple_open_input_destroy(KirinoAppleOpenInput *input) { delete input; }

struct KirinoAppleWorker {
  KirinoAppleFailureDetail failure{};
  /* Kept apart from failure, which each converter call clears on entry. */
  KirinoAppleLimitDetail limit{};
  /* A refusal from admit_storage counts only if the demux call fails with it. */
  KirinoAppleLimitDetail admission_limit{};

  KirinoStatus exceed(KirinoAppleBudget budget, KirinoMediaKind kind,
                      kirino::apple::LimitValue bound = {}, kirino::apple::LimitValue used = {},
                      kirino::apple::LimitValue requested = {}, uint32_t reason = 0) {
    return kirino::apple::exceed(limit, budget, kind, bound, used, requested, reason);
  }

  KirinoStatus adopt_conversion_limit(KirinoStatus status) {
    if (status == KIRINO_LIMIT)
      kirino::apple::adopt(limit, failure.limit);
    return status;
  }

  KirinoStatus lane_limit(KirinoMediaKind kind, size_t bytes_limit, size_t used, size_t cost,
                          size_t count, bool admitting) {
    const bool bytes =
        admitting ? cost > bytes_limit || used > bytes_limit - cost : used > bytes_limit;
    if (bytes)
      return exceed(KIRINO_APPLE_BUDGET_PACKET_BYTES, kind, bytes_limit, used,
                    admitting ? kirino::apple::LimitValue(cost) : std::nullopt);
    return exceed(KIRINO_APPLE_BUDGET_PACKET_COUNT, kind, lane_packet_count, count,
                  admitting ? kirino::apple::LimitValue(1) : std::nullopt);
  }

  KirinoStatus kd_result(KDStatus status, kirino::apple::LimitValue bytes = {}) {
    const auto result = kd_status(status);
    if (result != KIRINO_LIMIT)
      return result;
    // KD does not expose its pending counters or which bound refused, so only
    // an input above the byte bound names the bound.
    if (bytes && *bytes > kd_config.max_pending_bytes)
      return exceed(KIRINO_APPLE_BUDGET_DEINTERLACE, KIRINO_MEDIA_VIDEO,
                    kd_config.max_pending_bytes, {}, bytes);
    return exceed(KIRINO_APPLE_BUDGET_DEINTERLACE, KIRINO_MEDIA_VIDEO, {}, {}, bytes);
  }

  void classify_demux_limit() {
    kirino::apple::adopt(limit, admission_limit);
    kirino::apple::adopt(limit, input.exceeded);
    if (limit.budget != KIRINO_APPLE_BUDGET_NONE || demux->io.status() != KIRINO_LIMIT)
      return;
    switch (demux->io.limit_reason()) {
    case kirino::ReadLimit::bytes:
      exceed(KIRINO_APPLE_BUDGET_INPUT, KIRINO_MEDIA_UNKNOWN, {}, demux->io.byte_count(), {},
             KIRINO_APPLE_INPUT_LIMIT_BYTES);
      break;
    case kirino::ReadLimit::reads:
      exceed(KIRINO_APPLE_BUDGET_INPUT, KIRINO_MEDIA_UNKNOWN, {}, demux->io.read_count(), {},
             KIRINO_APPLE_INPUT_LIMIT_READS);
      break;
    case kirino::ReadLimit::deadline:
      exceed(KIRINO_APPLE_BUDGET_INPUT, KIRINO_MEDIA_UNKNOWN, {}, {}, {},
             KIRINO_APPLE_INPUT_LIMIT_DEADLINE);
      break;
    case kirino::ReadLimit::none:
      break;
    }
  }

  std::unique_ptr<KirinoAppleOpenInput> opening;
  MeteredSource &input;

  explicit KirinoAppleWorker(std::unique_ptr<KirinoAppleOpenInput> prepared)
      : opening(std::move(prepared)), input(opening->meter), byte_target(opening->byte_target) {
    media_limit = opening->config.decode.max_frame_bytes
                      ? opening->config.decode.max_frame_bytes
                      : opening->config.video_budget->state->limits.max_image_bytes;
  }

  size_t media_limit;
  std::optional<uint64_t> byte_target;
  KirinoAppleSeekStart seek_start{};
  Owned<KirinoDemux, kirino_demux_destroy> demux{nullptr, kirino_demux_destroy};
  Owned<KirinoCatalog, kirino_catalog_release> catalog{nullptr, kirino_catalog_release};
  std::vector<DecoderSlot> decoders;
  std::deque<DecoderSlot> queued_runs;
  uint64_t late_run_bytes = 0;
  KirinoDecodeConfig decode_config{};
  std::unique_ptr<PipelineReplacement> replacement;
  Owned<KirinoMediaCatalog, kirino_media_catalog_release> common{nullptr,
                                                                 kirino_media_catalog_release};

  KirinoStatus refresh_common() {
    KirinoMediaCatalog *next = nullptr;
    auto status = kirino_demux_media_catalog(demux.get(), &next);
    if (status == KIRINO_OK)
      common.reset(next);
    return status;
  }

  int32_t ts_pid(KirinoTrackID id) const {
    const auto *track = common_track(*kirino_media_catalog_view(common.get()), id);
    return track && track->transport.kind == KIRINO_TRANSPORT_TS ? track->transport.value.ts.pid
                                                                 : -1;
  }

  uint16_t ts_service() const {
    if (!catalog)
      return 0;
    const auto &view = *kirino_catalog_view(catalog.get());
    for (size_t i = 0; i < view.service_count; ++i)
      if (same_identity(view.services[i].id, view.selected_service) &&
          view.services[i].transport.kind == KIRINO_TRANSPORT_TS)
        return view.services[i].transport.value.ts.service_id;
    return 0;
  }

  uint64_t generation = 0;
  uint64_t work_revision = 0;
  kirino::timing::SeekRateObserver seek_rate;
  bool initial_admission = true;
  KirinoAudioSelectionCommand audio_command{}, video_command{};
  KirinoSelectionResult audio_result{}, video_result{};
  uint64_t audio_revision = 0, video_revision = 0;
  uint64_t audio_recovery_bytes = 8 * 1024 * 1024;
  // High-bitrate video sends several megabytes between random access points, and
  // losing one in a damaged recording leaves it undecodable until a later one.
  uint64_t video_recovery_bytes = 32 * 1024 * 1024;
  uint32_t audio_recovery_milliseconds = 5000;
  uint32_t seek_read_milliseconds = 0;

  struct CaptionStore {
    KirinoTrackID identity;
    KirinoCaptionPlane plane;
    Owned<KirinoAppleCaptions, kirino_apple_captions_release> handle;
  };

  std::vector<CaptionStore> caption_stores;
  uint64_t caption_catalog_revision = 0;
  uint64_t caption_store_revision = 0; // Advances whenever the store set changes.
  Owned<KirinoCaptionBudget, kirino_caption_budget_release> caption_budget{
      nullptr, kirino_caption_budget_release};
  KirinoCommercialDetector *commercial_detector = nullptr;
  std::shared_ptr<const KirinoClockEvidence> caption_clock;
  std::deque<int64_t> pending_caption_offsets;

  uint64_t sequence = 0, video_overflows = 0;
  uint64_t video_sample_serial = 0, video_frame_serial = 0;
  CMVideoFormatDescriptionRef video_description = nullptr;
  uint64_t produced_audio_buffers = 0, produced_video_frames = 0, discarded_video_offers = 0;
  uint64_t invalid_data = 0, video_recovery_limits = 0;
  KirinoTime position{};
  KirinoTime epoch_start{};
  // Audio is read up to about 2.7 s ahead of decoded video, and the video
  // between them queues here. 64 MiB holds about 5 s of 100 Mbit/s 8K video.
  size_t video_packet_limit = 64 * 1024 * 1024, audio_packet_limit = 8 * 1024 * 1024;
  size_t lane_packet_count = 4096;
  bool storage_video_recovery = false;
  void *parent_buffer_admission_context = nullptr;
  KirinoStatus (*parent_buffer_admission)(void *, KirinoMediaKind, uint64_t) = nullptr;
  size_t peak_audio_packet_count = 0, peak_video_packet_count = 0;
  bool deadline_suspended = false;
  std::chrono::steady_clock::time_point suspended_at{};
  size_t peak_audio_packet_bytes = 0, peak_video_packet_bytes = 0;
  Owned<KDProcessor, kd_destroy> kd{nullptr, kd_destroy};
  Owned<KirinoAppleVideoConverter, kirino_apple_video_converter_destroy> video_converter{
      nullptr, kirino_apple_video_converter_destroy};
  KDConfig kd_config{8, 128 * 1024 * 1024, {}};
  bool inverse_telecine = false;
  bool kd_draining = false, kd_ended = false;
  bool kd_format_reset = false, pending_retried = false;
  std::deque<VideoInterval> intervals;
  CVPixelBufferRef pending_pixel = nullptr;
  KDFrame pending_video{};
  VideoInterval pending_interval{};

  /* Image format of the frames directed to kd, without the field order. A
   * progressive picture in the same format, such as a film or pulldown frame in
   * interlaced MPEG-2, keeps the deinterlacer and its history. A different
   * format, such as HEVC P010 after MPEG-2, drains and replaces it. */
  struct KDImage {
    int32_t width, height, bit_depth;
    KirinoPixelFormat pixel_format;
    bool hardware;
    int32_t sar_num, sar_den;
    KirinoColourRange colour_range;
    int32_t colour_primaries, colour_transfer, colour_matrix;
    KirinoChromaLocation chroma_location;
    bool operator==(const KDImage &) const = default;
  };

  static KDImage kd_image_of(const KirinoFrameView &v) {
    return {v.width,           v.height,        v.bit_depth,
            v.pixel_format,    v.hardware,      v.sar_num,
            v.sar_den,         v.colour_range,  v.colour_primaries,
            v.colour_transfer, v.colour_matrix, v.chroma_location};
  }

  std::optional<KDImage> kd_image;
  KirinoStatus terminal = KIRINO_AGAIN;
  CMTime seek_target = kCMTimeInvalid;
  // A byte seek that estimates a media time keeps dropping output before it.
  CMTime seek_trim = kCMTimeInvalid;
  std::vector<KirinoTrackID> seek_pending_tracks;

  struct Remembered {
    Packet packet{nullptr, kirino_packet_release};
    KirinoTrackID identity;
  };

  std::deque<Remembered> packets;
  std::deque<Packet> replay_packets;
  size_t packet_bytes = 0;
  static constexpr size_t replay_limit = 8 * 1024 * 1024, packet_limit = 8192;

  void remember(KirinoPacket *packet) {
    const auto &v = *kirino_packet_view(packet);
    if (v.codec != KIRINO_CODEC_AAC && v.codec != KIRINO_CODEC_AAC_LATM &&
        v.codec != KIRINO_CODEC_H264 && v.codec != KIRINO_CODEC_MPEG2VIDEO &&
        v.codec != KIRINO_CODEC_HEVC)
      return;
    if (!packets.empty() && kirino_packet_view(packets.back().packet.get())->epoch != v.epoch) {
      packets.clear();
      packet_bytes = 0;
    }
    if (packet_cost(packet) > replay_limit)
      return;
    while (!packets.empty() &&
           (packet_bytes + packet_cost(packet) > replay_limit || packets.size() >= packet_limit)) {
      packet_bytes -= packet_cost(packets.front().packet.get());
      packets.pop_front();
    }
    const auto *binding = kirino_packet_run(packet);
    auto id = binding ? binding->track.id : KirinoTrackID{};
    if (!id.value)
      return;
    kirino_packet_retain(packet);
    packet_bytes += packet_cost(packet);
    packets.push_back({Packet(packet, kirino_packet_release), id});
  }

  bool replay_for(DecoderSlot &slot, KirinoTime position) {
    if (!position.valid || position.timescale <= 0)
      return terminal == KIRINO_AGAIN;
    auto target = CMTimeMake(position.value, position.timescale);
    auto earliest = CMTimeSubtract(target, CMTimeMake(2, 1));
    auto begin = packets.end();
    for (auto it = packets.begin(); it != packets.end(); ++it) {
      const auto &p = *kirino_packet_view(it->packet.get());
      if (!same_identity(it->identity, slot.public_id) || p.epoch != decode_config.epoch ||
          !p.pts.valid)
        continue;
      auto pts = CMTimeMake(p.pts.value, p.pts.timescale);
      if (CMTimeCompare(pts, earliest) < 0)
        continue;
      if (slot.kind == KIRINO_MEDIA_VIDEO && !p.random_access)
        continue;
      if (begin == packets.end() || CMTimeCompare(pts, target) <= 0)
        begin = it;
      if (CMTimeCompare(pts, target) > 0)
        break;
    }
    if (begin == packets.end())
      return terminal == KIRINO_AGAIN;
    size_t retained = 0;
    for (const auto &p : replay_packets)
      retained += packet_cost(p.get());
    for (auto it = begin; it != packets.end(); ++it) {
      const auto &p = *kirino_packet_view(it->packet.get());
      if (!same_identity(it->identity, slot.public_id) || p.epoch != decode_config.epoch)
        continue;
      if (packet_cost(it->packet.get()) > replay_limit - retained ||
          replay_packets.size() >= packet_limit)
        return false;
      retained += packet_cost(it->packet.get());
      kirino_packet_retain(it->packet.get());
      replay_packets.emplace_back(it->packet.get(), kirino_packet_release);
    }
    return true;
  }

  void remove_kind(KirinoMediaKind kind) {
    auto is_kind = [&](KirinoTrackID pid) {
      for (const auto &slot : decoders)
        if (slot.id == pid && slot.kind == kind)
          return true;
      for (const auto &slot : queued_runs)
        if (slot.id == pid && slot.kind == kind)
          return true;
      if (replacement)
        for (const auto &slot : replacement->decoders)
          if (slot.id == pid && slot.kind == kind)
            return true;
      return false;
    };
    std::erase_if(replay_packets,
                  [&](auto &p) { return is_kind(kirino_packet_view(p.get())->track); });
    if (replacement) {
      for (const auto &slot : decoders)
        if (slot.kind == kind)
          std::erase(replacement->preserved, slot.id);
      std::erase_if(replacement->decoders, [=](auto &s) { return s.kind == kind; });
    }
    std::erase_if(queued_runs, [=](auto &s) { return s.kind == kind; });
    std::erase_if(decoders, [=](auto &s) { return s.kind == kind; });
    if (kind == KIRINO_MEDIA_VIDEO) {
      if (pending_pixel)
        CVPixelBufferRelease(pending_pixel);
      pending_pixel = nullptr;
      kd.reset();
      kirino_apple_video_converter_reset(video_converter.get());
      intervals.clear();
      kd_draining = kd_ended = kd_format_reset = false;
      kd_image.reset();
    }
  }

  void reset_captions() {
    const auto &legacy = *kirino_catalog_view(catalog.get());
    const auto &current = *kirino_media_catalog_view(common.get());
    if (!caption_budget) {
      KirinoCaptionBudget *raw = nullptr;
      if (kirino_caption_budget_create(nullptr, &raw) == KIRINO_OK)
        caption_budget.reset(raw);
    }
    auto old = std::move(caption_stores);
    caption_stores.clear();
    for (size_t n = 0; n < current.track_count && caption_stores.size() < 16; ++n) {
      const auto &track = current.tracks[n];
      if (track.caption_plane == KIRINO_CAPTION_PLANE_UNKNOWN ||
          track.decode.state == KIRINO_CAPABILITY_UNSUPPORTED ||
          !same_identity(track.service, legacy.selected_service))
        continue;
      auto found = std::find_if(old.begin(), old.end(), [&](auto &entry) {
        return same_identity(entry.identity, track.id) && entry.plane == track.caption_plane;
      });
      if (found != old.end() &&
          kirino_apple_captions_identity(found->handle.get()).format == track.caption_format &&
          kirino_apple_captions_identity(found->handle.get()).profile == track.caption_profile &&
          kirino_apple_captions_identity(found->handle.get()).epoch == legacy.epoch &&
          kirino_apple_captions_identity(found->handle.get()).observation.acquisition_epoch ==
              current.observation.acquisition_epoch &&
          kirino_apple_captions_identity(found->handle.get()).has_caption_timing ==
              track.has_caption_timing &&
          kirino_apple_captions_identity(found->handle.get()).caption_timing ==
              track.caption_timing) {
        caption_stores.push_back(std::move(*found));
        continue;
      }
      KirinoCaptionConfig config{};
      config.epoch = legacy.epoch;
      config.source = current.source;
      config.observation = current.observation;
      config.component = track.id;
      config.plane = track.caption_plane;
      config.format = track.caption_format;
      config.profile = track.caption_profile;
      config.has_caption_timing = track.has_caption_timing;
      config.caption_timing = track.caption_timing;
      config.budget = caption_budget.get();
      config.max_captions = 128;
      config.max_input_bytes = 256 * 1024;
      config.max_regions = 64;
      KirinoAppleCaptions *raw = nullptr;
      if (caption_budget && kirino_apple_captions_create(&config, &raw) == KIRINO_OK)
        caption_stores.push_back(
            {track.id, track.caption_plane, {raw, kirino_apple_captions_release}});
    }
    caption_catalog_revision = current.revision;
    const bool same =
        old.size() == caption_stores.size() &&
        std::equal(old.begin(), old.end(), caption_stores.begin(),
                   [](const auto &a, const auto &b) { return a.handle.get() == b.handle.get(); });
    if (!same)
      ++caption_store_revision;
  }

  void observe_captions(const KirinoPacket *packet) {
    if (packet->clock && packet->clock->point.kind == KIRINO_TRANSPORT_TS &&
        packet->clock->ts().sid == ts_service())
      caption_clock = packet->clock;
    if (caption_stores.empty())
      return;
    const auto &v = *kirino_packet_view(packet);
    Owned<KirinoClockPublication, kirino_clock_publication_release> publication(
        nullptr, kirino_clock_publication_release);
    KirinoClockPublication *raw = nullptr;
    if (kirino_demux_clock_publication(demux.get(), &raw) == KIRINO_OK)
      publication.reset(raw);
    const auto &current = *kirino_media_catalog_view(common.get());
    // Detection times come from TS clock evidence. MMT has no TS analysis, so
    // its offsets would never resolve.
    const auto *ts_analysis = demux->analysis ? demux->analysis->ts() : nullptr;
    const bool detectable = ts_analysis && ts_analysis->clocks;
    auto make_clock = [&](int64_t offset) {
      KirinoCaptionFeedClock clock{};
      clock.observation = current.observation;
      clock.physical_offset = offset;
      clock.publication = publication.get();
      if (caption_clock && offset >= 0 && detectable) {
        clock.detection_time =
            ts_analysis->clocks->observation_time(uint64_t(offset), *caption_clock);
        clock.anchor = kirino::timing::evidence_stamp(caption_clock);
        if (clock.detection_time.valid)
          clock.anchor.time = clock.detection_time;
      }
      return clock;
    };
    for (auto it = pending_caption_offsets.begin(); it != pending_caption_offsets.end();) {
      auto clock = make_clock(*it);
      for (auto &entry : caption_stores)
        kirino_apple_captions_update_clock(entry.handle.get(), &clock);
      if (clock.detection_time.valid ||
          (publication && publication->observation_floor && *it >= 0 &&
           uint64_t(*it) < *publication->observation_floor))
        it = pending_caption_offsets.erase(it);
      else
        ++it;
    }
    auto current_clock = make_clock(v.physical_offset);
    for (auto &entry : caption_stores)
      kirino_apple_captions_update_clock(entry.handle.get(), &current_clock);
    for (auto &entry : caption_stores)
      if (same_identity(entry.identity, v.track)) {
        auto clock = make_clock(v.physical_offset);
        kirino_apple_captions_feed_at(entry.handle.get(), packet, &clock);
        if (entry.plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE && detectable &&
            !clock.detection_time.valid && v.physical_offset >= 0) {
          if (pending_caption_offsets.size() < 128 &&
              std::find(pending_caption_offsets.begin(), pending_caption_offsets.end(),
                        v.physical_offset) == pending_caption_offsets.end())
            pending_caption_offsets.push_back(v.physical_offset);
        }
      }
    auto clock = make_clock(v.physical_offset);
    for (auto &entry : caption_stores)
      kirino_apple_captions_update_clock(entry.handle.get(), &clock);
  }

  KirinoStatus update_pipeline(Packet &packet) {
    const auto &view = *kirino_packet_view(packet.get());
    const bool changed_epoch = view.epoch != decode_config.epoch;
    kirino_media_catalog_retain(common.get());
    Owned<KirinoMediaCatalog, kirino_media_catalog_release> previous_common(
        common.get(), kirino_media_catalog_release);
    auto refreshed = refresh_common();
    if (refreshed != KIRINO_OK)
      return refreshed;
    const auto &information = *kirino_media_catalog_view(common.get());
    if (std::any_of(caption_stores.begin(), caption_stores.end(), [&](auto &entry) {
          return kirino_apple_captions_identity(entry.handle.get()).observation.acquisition_epoch !=
                 information.observation.acquisition_epoch;
        })) {
      caption_clock.reset();
      pending_caption_offsets.clear();
    }
    if (caption_catalog_revision != information.revision)
      reset_captions();
    bool changed_identity = std::any_of(decoders.begin(), decoders.end(), [&](const auto &slot) {
      return !common_track(information, slot.public_id);
    });
    for (const auto &entry : caption_stores)
      if (!common_track(information, entry.identity))
        changed_identity = true;
    if (!changed_epoch && !changed_identity &&
        !kirino_demux_catalog_changed(demux.get(), catalog.get()))
      return KIRINO_OK;
    KirinoCatalog *raw = nullptr;
    auto status = kirino_demux_catalog(demux.get(), &raw);
    if (status != KIRINO_OK)
      return status;
    if (!changed_epoch) {
      const auto &current = *kirino_catalog_view(raw);
      auto preserve_absent = [&](KirinoMediaKind kind, const KirinoAudioSelectionCommand &command) {
        return !lane(kind) && same_selected_track(*kirino_catalog_view(catalog.get()),
                                                  *kirino_media_catalog_view(previous_common.get()),
                                                  current, information, command, kind);
      };
      auto refresh_selection = [&](KirinoMediaKind kind, const KirinoAudioSelectionCommand &command,
                                   KirinoSelectionResult &result) {
        if (preserve_absent(kind, command))
          return;
        KirinoSelectionResult updated{};
        const auto *chosen = choose_track(current, information, command, kind, updated);
        if (result.state == KIRINO_SELECTION_PENDING) {
          const auto *slot = lane(kind);
          if (slot && chosen && same_identity(slot->public_id, chosen->id))
            return;
          if (slot)
            remove_kind(kind);
        }
        result = updated;
      };
      refresh_selection(KIRINO_MEDIA_AUDIO, audio_command, audio_result);
      refresh_selection(KIRINO_MEDIA_VIDEO, video_command, video_result);
      catalog.reset(raw);
      audio_result.media_revision = audio_revision;
      video_result.media_revision = video_revision;
      reset_captions();
      return KIRINO_OK;
    }
    // A new epoch replaces every decoder; nothing from the old one is kept.
    remove_kind(KIRINO_MEDIA_AUDIO);
    remove_kind(KIRINO_MEDIA_VIDEO);
    auto next = std::make_unique<PipelineReplacement>();
    next->catalog.reset(raw);
    status = make_decoders(*kirino_catalog_view(raw), *kirino_media_catalog_view(common.get()),
                           decode_config, audio_command, audio_revision + 1, next->audio_result,
                           video_command, video_revision + 1, next->video_result, decoders,
                           next->decoders);
    if (status != KIRINO_OK)
      return status;
    next->video_changed = true;
    epoch_start = view.pts;
    next->first = std::move(packet);
    replacement = std::move(next);
    return install_replacement();
  }

  bool preserve_decoder(const DecoderSlot &slot) const {
    return replacement && std::find(replacement->preserved.begin(), replacement->preserved.end(),
                                    slot.id) != replacement->preserved.end();
  }

  KirinoStatus install_replacement() {
    ++work_revision;
    for (auto &slot : decoders)
      if (preserve_decoder(slot))
        replacement->decoders.push_back(std::move(slot));
    const bool video_changed = replacement->video_changed;
    bool audio_preserved = replacement->preserve_absent_audio ||
                           std::any_of(decoders.begin(), decoders.end(), [&](const auto &slot) {
                             return slot.kind == KIRINO_MEDIA_AUDIO && preserve_decoder(slot);
                           });
    const auto next_audio = replacement->audio_result;
    if (!audio_preserved && (audio_result.state != next_audio.state ||
                             !same_identity(audio_result.applied_track, next_audio.applied_track) ||
                             next_audio.state == KIRINO_SELECTION_AVAILABLE))
      ++audio_revision;
    if (!audio_preserved)
      audio_result = next_audio;
    audio_result.media_revision = audio_revision;
    const auto next_video = replacement->video_result;
    if (video_changed && (video_result.state != next_video.state ||
                          !same_identity(video_result.applied_track, next_video.applied_track) ||
                          next_video.state == KIRINO_SELECTION_AVAILABLE))
      ++video_revision;
    if (video_changed)
      video_result = next_video;
    video_result.media_revision = video_revision;
    if (video_changed)
      if (auto *old = lane(KIRINO_MEDIA_VIDEO); old && old->ready)
        ++discarded_video_offers;
    catalog = std::move(replacement->catalog);
    decoders = std::move(replacement->decoders);
    auto first = std::move(replacement->first);
    replacement.reset();
    decode_config.epoch = kirino_catalog_view(catalog.get())->epoch;
    if (video_changed) {
      if (pending_pixel)
        CVPixelBufferRelease(pending_pixel);
      pending_pixel = nullptr;
      if (kd)
        kd_reset(kd.get(), decode_config.epoch);
      kirino_apple_video_converter_reset(video_converter.get());
      kd_draining = kd_ended = kd_format_reset = false;
      kd_image.reset();
      intervals.clear();
    }
    reset_captions();
    if (first) {
      observe_captions(first.get());
      auto routed = route(std::move(first));
      if (routed != KIRINO_OK)
        return routed;
    }
    if (CMTIME_IS_NUMERIC(seek_target)) {
      std::erase_if(seek_pending_tracks, [&](KirinoTrackID id) {
        return std::none_of(decoders.begin(), decoders.end(),
                            [=](auto &slot) { return slot.id == id; });
      });
      for (const auto &slot : decoders)
        if (slot.decoder && !slot.has_start &&
            std::find(seek_pending_tracks.begin(), seek_pending_tracks.end(), slot.id) ==
                seek_pending_tracks.end())
          seek_pending_tracks.push_back(slot.id);
    }
    return KIRINO_OK;
  }

  ~KirinoAppleWorker() {
    if (video_description)
      CFRelease(video_description);
    if (pending_pixel)
      CVPixelBufferRelease(pending_pixel);
  }

  KirinoStatus video_sample(CVPixelBufferRef pixel, CMTime pts, CMTime duration, uint64_t epoch,
                            KirinoTrackID track, uint64_t format, KirinoTrackID identity,
                            uint64_t revision,
                            const std::shared_ptr<const KirinoClockEvidence> &clock,
                            uint64_t frame_serial, uint8_t output_index,
                            KirinoSourcePosition source_position, KirinoAppleMedia **out) {
    if (video_sample_serial == UINT64_MAX)
      return exceed(KIRINO_APPLE_BUDGET_COUNTER, KIRINO_MEDIA_VIDEO, UINT64_MAX,
                    video_sample_serial, 1, KIRINO_APPLE_COUNTER_VIDEO_SAMPLE_SERIAL);
    if (!CMTIME_IS_NUMERIC(pts) || !CMTIME_IS_NUMERIC(duration) ||
        CMTimeCompare(duration, kCMTimeZero) <= 0)
      return KIRINO_INVALID_DATA;
    auto slot = std::find_if(decoders.begin(), decoders.end(), [&](auto &s) {
      return s.kind == KIRINO_MEDIA_VIDEO && same_identity(s.public_id, identity) &&
             s.media_revision == revision;
    });
    if (slot == decoders.end())
      return KIRINO_AGAIN;
    if (CMTIME_IS_NUMERIC(slot->minimum_time)) {
      if (CMTimeCompare(CMTimeAdd(pts, duration), slot->minimum_time) <= 0)
        return KIRINO_AGAIN;
      slot->minimum_time = kCMTimeInvalid;
      slot->recovering = false;
    }
    if (CVPixelBufferGetDataSize(pixel) > media_limit)
      return exceed(KIRINO_APPLE_BUDGET_FRAME_BYTES, KIRINO_MEDIA_VIDEO, media_limit, {},
                    CVPixelBufferGetDataSize(pixel));
    auto media = std::make_unique<KirinoAppleMedia>();
    NSDictionary *timing_info = @{
      @"value" : @(pts.value),
      @"scale" : @(pts.timescale),
      @"duration" : @(duration.value),
      @"durationScale" : @(duration.timescale),
      @"workerGeneration" : @(generation),
      @"nativeEpoch" : @(epoch)
    };
    CVBufferSetAttachment(pixel, CFSTR("org.libkirino.presentation"),
                          (__bridge CFDictionaryRef)timing_info, kCVAttachmentMode_ShouldPropagate);
    if (!video_description ||
        !CMVideoFormatDescriptionMatchesImageBuffer(video_description, pixel)) {
      CMVideoFormatDescriptionRef description = nullptr;
      auto platform =
          CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixel, &description);
      if (platform != noErr) {
        failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                   KIRINO_UNSUPPORTED,
                   KIRINO_OK,
                   KIRINO_APPLE_PLATFORM_OS_STATUS,
                   platform,
                   false,
                   true};
        return KIRINO_UNSUPPORTED;
      }
      if (video_description)
        CFRelease(video_description);
      video_description = description;
    }
    CMSampleTimingInfo timing{duration, pts, kCMTimeInvalid};
    auto status = CMSampleBufferCreateReadyWithImageBuffer(
        kCFAllocatorDefault, pixel, video_description, &timing, &media->sample);
    if (status != noErr) {
      failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                 KIRINO_IO_ERROR,
                 KIRINO_OK,
                 KIRINO_APPLE_PLATFORM_OS_STATUS,
                 status,
                 false,
                 true};
      return KIRINO_IO_ERROR;
    }
    media->view = {KIRINO_MEDIA_VIDEO,
                   identity,
                   ts_pid(track),
                   epoch,
                   format,
                   0,
                   revision,
                   CVPixelBufferGetDataSize(pixel),
                   ++video_sample_serial,
                   frame_serial,
                   output_index,
                   source_position};
    media->view.video_processing = output_index ? KIRINO_APPLE_VIDEO_PROCESSING_DEINTERLACED
                                                : KIRINO_APPLE_VIDEO_PROCESSING_PROGRESSIVE;
    if (clock && same_identity(clock->point.track, identity))
      media->clock = kirino::timing::bind_media_clock(
          clock, {pts.value, pts.timescale, epoch, true},
          {duration.value, duration.timescale, epoch, true}, epoch);
    *out = media.release();
    return KIRINO_OK;
  }

  KirinoStatus receive_kd(KirinoAppleMedia **out) {
    KDOutput *raw = nullptr;
    auto status = kd_receive(kd.get(), &raw);
    Owned<KDOutput, kd_output_release> output(raw, kd_output_release);
    if (status != KD_OK) {
      if (status == KD_END && !kd_ended) {
        kd_ended = true;
        ++work_revision;
      }
      return kd_result(status);
    }
    ++work_revision;
    const auto &frame = *kd_output_view(raw);
    if (intervals.empty() || CMTimeCompare(frame.pts, intervals.front().start) < 0 ||
        CMTimeCompare(frame.pts, intervals.front().end) >= 0)
      return KIRINO_IO_ERROR;
    auto interval = intervals.front();
    if (interval.output_index > 2)
      return KIRINO_IO_ERROR;
    if (interval.output_index != 0)
      ++intervals.front().output_index;
    auto result =
        video_sample(frame.buffer, frame.pts, frame.duration, frame.epoch, interval.track,
                     interval.format, interval.identity, interval.revision, interval.clock,
                     interval.frame_serial, interval.output_index, interval.source_position, out);
    if (CMTimeCompare(CMTimeAdd(frame.pts, frame.duration), interval.end) == 0)
      intervals.pop_front();
    return result;
  }

  /* Set by convert() when KIRINO_AGAIN means "retry this same frame later"
   * (deinterlacer drain or temporary video budget pressure). Other AGAIN
   * results, such as frames before a seek minimum, consume the frame. */
  bool conversion_retry = false;

  KirinoStatus convert(KirinoFrame *frame, KirinoTrackID track, KirinoAppleMedia **out,
                       const kirino::apple::InverseTelecine::Output *film = nullptr) {
    conversion_retry = false;
    const auto &view = *kirino_frame_view(frame);
    if (view.kind == KIRINO_MEDIA_AUDIO) {
      auto slot = std::find_if(decoders.begin(), decoders.end(),
                               [=](const auto &slot) { return slot.id == track; });
      if (slot == decoders.end())
        return KIRINO_INVALID_DATA;
      if (CMTIME_IS_NUMERIC(slot->minimum_time)) {
        auto pts = CMTimeMake(view.pts.value, view.pts.timescale);
        auto duration = CMTimeMake(view.duration.value, view.duration.timescale);
        if (!view.pts.valid || !view.duration.valid ||
            CMTimeCompare(CMTimeAdd(pts, duration), slot->minimum_time) <= 0)
          return KIRINO_AGAIN;
        slot->minimum_time = kCMTimeInvalid;
      }
      if (commercial_detector && !demux->mmt)
        kirino_commercial_detector_feed_audio_scoped(
            commercial_detector, &view, {generation, view.epoch, slot->media_revision});
      auto media = std::make_unique<KirinoAppleMedia>();
      auto status =
          kirino_apple_copy_audio_sample(frame, audio_command.output, &media->sample, &failure);
      if (status != KIRINO_OK)
        return status;
      media->view = {view.kind,
                     track,
                     ts_pid(track),
                     view.epoch,
                     view.format_id,
                     slot->media_revision,
                     0,
                     CMSampleBufferGetTotalSampleSize(media->sample)};
      media->view.source_position = view.source_position;
      if (frame->clock && same_identity(frame->clock->point.track, slot->public_id))
        media->clock = frame->clock;
      *out = media.release();
      return KIRINO_OK;
    }
    const auto slot =
        std::find_if(decoders.begin(), decoders.end(), [=](auto &s) { return s.id == track; });
    if (slot == decoders.end())
      return KIRINO_AGAIN;
    if (!view.pts.valid || !view.duration.valid)
      return KIRINO_INVALID_DATA;
    // A film cycle starts after every fallback output has been emitted. Never
    // interpolate across it, or expose the new cadence ahead of the old one.
    const bool progressive_bypass =
        view.field_order == KIRINO_FIELD_PROGRESSIVE && kd_image != kd_image_of(view);
    const bool kd_bypass = film || progressive_bypass;
    if (kd_bypass && kd && !kd_ended) {
      if (!kd_draining) {
        auto status = kd_drain(kd.get());
        if (status != KD_OK && status != KD_END && status != KD_AGAIN)
          return kd_result(status);
        if (status != KD_AGAIN)
          kd_draining = true;
      }
      conversion_retry = true;
      return KIRINO_AGAIN;
    }
    if (kd_bypass && kd) {
      kd.reset();
      intervals.clear();
      kd_draining = kd_ended = kd_format_reset = false;
    }
    // Keep only the format across film. Same-format progressive pictures
    // can then seed a fresh history for the next interlaced picture.
    if (progressive_bypass)
      kd_image.reset();
    auto convert_input = !kd_bypass && kd_config.method.algorithm == KD_ALGORITHM_BWDIF
                             ? kirino::apple::copy_bwdif_input
                             : kirino_apple_video_converter_copy_pixel_buffer;
    auto status = adopt_conversion_limit(
        film ? kirino::apple::copy_film(video_converter.get(), *frame, *film->last, &pending_pixel,
                                        &failure)
             : convert_input(video_converter.get(), frame, &pending_pixel, &failure));
    if (status == KIRINO_AGAIN)
      conversion_retry = true;
    if (status != KIRINO_OK)
      return status;
    if (const auto bytes = kd::input_bytes(pending_pixel); bytes > media_limit) {
      CVPixelBufferRelease(pending_pixel);
      pending_pixel = nullptr;
      return exceed(KIRINO_APPLE_BUDGET_FRAME_BYTES, KIRINO_MEDIA_VIDEO, media_limit, {}, bytes);
    }
    const auto consumed = film ? film->inputs : 1;
    if (video_frame_serial > UINT64_MAX - consumed)
      return exceed(KIRINO_APPLE_BUDGET_COUNTER, KIRINO_MEDIA_VIDEO, UINT64_MAX, video_frame_serial,
                    consumed, KIRINO_APPLE_COUNTER_VIDEO_FRAME_SERIAL);
    const auto frame_serial = video_frame_serial + 1;
    video_frame_serial += consumed;
    auto pts = film ? film->pts : CMTimeMake(view.pts.value, view.pts.timescale);
    auto duration =
        film ? film->duration : CMTimeMake(view.duration.value, view.duration.timescale);
    if (kd_bypass) {
      auto result =
          video_sample(pending_pixel, pts, duration, view.epoch, track, view.format_id,
                       slot->public_id, slot->media_revision, film ? film->clock : frame->clock,
                       frame_serial, 0, view.source_position, out);
      if (result == KIRINO_OK) {
        (*out)->view.video_software_decoded = !view.hardware;
        if (film)
          (*out)->view.video_processing = KIRINO_APPLE_VIDEO_PROCESSING_INVERSE_TELECINE;
      }
      CVPixelBufferRelease(pending_pixel);
      pending_pixel = nullptr;
      return result;
    }
    if (!kd) {
      KDProcessor *raw = nullptr;
      auto status = kd_create(&kd_config, &raw);
      if (status != KD_OK)
        return kd_result(status);
      kd.reset(raw);
    }
    kd_image = kd_image_of(view);
    auto order = view.field_order == KIRINO_FIELD_TOP_FIRST      ? KD_TOP_FIRST
                 : view.field_order == KIRINO_FIELD_BOTTOM_FIRST ? KD_BOTTOM_FIRST
                 : view.field_order == KIRINO_FIELD_PROGRESSIVE  ? KD_PROGRESSIVE
                                                                 : KD_UNKNOWN;
    pending_video = {pending_pixel, pts, duration, view.epoch, order};
    pending_retried = false;
    pending_interval = {pts,
                        CMTimeAdd(pts, duration),
                        track,
                        view.format_id,
                        slot->public_id,
                        slot->media_revision,
                        frame->clock,
                        frame_serial,
                        static_cast<uint8_t>(order == KD_PROGRESSIVE ? 0 : 1),
                        view.source_position};
    return KIRINO_AGAIN;
  }

  DecoderSlot *lane(KirinoMediaKind kind) {
    auto it =
        std::find_if(decoders.begin(), decoders.end(), [=](auto &s) { return s.kind == kind; });
    return it == decoders.end() ? nullptr : &*it;
  }

  void recover_video(DecoderSlot &slot) {
    ++work_revision;
    ++video_overflows;
    if (slot.ready)
      ++discarded_video_offers;
    slot.packets.clear();
    slot.packet_bytes = 0;
    slot.ready.reset();
    slot.video_processing = KIRINO_APPLE_VIDEO_PROCESSING_NONE;
    // The held frame precedes the random access point recovery waits for.
    slot.conversion_pending.reset();
    slot.telecine.reset();
    kirino_decoder_reset(slot.decoder.get(), decode_config.epoch);
    slot.media_revision = ++video_revision;
    video_result.media_revision = video_revision;
    slot.needs_random_access = true;
    slot.has_start = false;
    slot.recovering = true;
    slot.recovery_limited = false;
    if (position.valid && position.timescale > 0)
      slot.minimum_time = CMTimeMake(position.value, position.timescale);
    slot.alignment_offset = input.total;
    slot.alignment_started = std::chrono::steady_clock::now();
    slot.codec_recovery = {};
    slot.ended = false;
    if (pending_pixel)
      CVPixelBufferRelease(pending_pixel);
    pending_pixel = nullptr;
    kd.reset();
    kirino_apple_video_converter_reset(video_converter.get());
    intervals.clear();
    kd_draining = kd_ended = kd_format_reset = false;
    kd_image.reset();
  }

  static void bind_run(DecoderSlot &slot, const KirinoDemuxRunView &run) {
    slot.run_id = run.run_id;
    slot.public_id = run.track.id;
    slot.definition = run.track;
    if (run.track.codec_config_size)
      slot.configuration.assign(run.track.codec_config,
                                run.track.codec_config + run.track.codec_config_size);
    slot.definition.codec_config = slot.configuration.data();
    slot.id = run.track.id;
    slot.kind = run.track.kind;
    slot.codec = run.track.codec;
    slot.time_base_num = run.track.time_base_num;
    slot.time_base_den = run.track.time_base_den;
    slot.membership_offset = run.observed_offset;
  }

  KirinoStatus start_run(DecoderSlot &slot, KirinoDecodeFailure *detail = nullptr) {
    slot.decoder.reset();
    slot.codec_recovery = {};
    slot.ended = false;
    auto config = decode_config;
    config.aac_selection = audio_command.dual_mono;
    slot.definition.codec_config = slot.configuration.data();
    KirinoDecoder *raw = nullptr;
    KirinoDecodeFailure failure{};
    auto status = kirino_decoder_create(&slot.definition, &config, &raw, &failure);
    if (detail)
      *detail = failure;
    if (status == KIRINO_OK)
      slot.decoder.reset(raw);
    if (status == KIRINO_LIMIT)
      exceed(KIRINO_APPLE_BUDGET_DECODER, slot.kind, {}, {}, {}, failure.reason);
    return status;
  }

  void finish_pending_decoder(KirinoMediaKind kind, KirinoStatus status,
                              KirinoDecodeFailure failure = {}) {
    auto &result = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
    if (result.state != KIRINO_SELECTION_PENDING)
      return;
    result.applied_revision = result.requested_revision;
    if (status == KIRINO_OK) {
      auto *slot = lane(kind);
      result.state = KIRINO_SELECTION_AVAILABLE;
      result.reason = KIRINO_SELECTION_NO_REASON;
      result.applied_track = slot->public_id;
      result.decoder_status = KIRINO_OK;
      result.decoder_failure = {};
      if (CMTIME_IS_NUMERIC(seek_target) ||
          (byte_target && seek_start.kind == KIRINO_APPLE_SEEK_PENDING))
        seek_pending_tracks.push_back(slot->id);
    } else {
      decoder_selection_failure(result, status, failure);
      remove_kind(kind);
    }
  }

  size_t queued_bytes(KirinoMediaKind kind, size_t *count = nullptr) const {
    size_t total = 0, packets = 0;
    auto add = [&](const DecoderSlot &slot) {
      if (slot.kind != kind)
        return;
      total += slot.packet_bytes + slot.configuration.capacity();
      packets += slot.packets.size();
    };
    for (const auto &s : decoders)
      add(s);
    for (const auto &s : queued_runs)
      add(s);
    if (count)
      *count = packets;
    return total;
  }

  KirinoStatus admit_storage(KirinoMediaKind kind, uint64_t projected) {
    if (parent_buffer_admission &&
        parent_buffer_admission(parent_buffer_admission_context, kind, projected) != KIRINO_OK)
      return KIRINO_LIMIT;
    if (kind != KIRINO_MEDIA_AUDIO && kind != KIRINO_MEDIA_VIDEO)
      return KIRINO_OK;
    const auto limit = kind == KIRINO_MEDIA_AUDIO ? audio_packet_limit : video_packet_limit;
    const auto refuse = [&] {
      return kirino::apple::exceed(admission_limit, KIRINO_APPLE_BUDGET_PACKET_BYTES, kind, limit,
                                   queued_bytes(kind), projected);
    };
    if (projected > limit)
      return refuse();
    if (queued_bytes(kind) <= limit - projected)
      return KIRINO_OK;
    if (kind != KIRINO_MEDIA_VIDEO)
      return refuse();
    auto release_video_packets = [&](DecoderSlot &slot) {
      if (slot.kind == KIRINO_MEDIA_VIDEO && !slot.packets.empty()) {
        slot.packets.clear();
        slot.packet_bytes = 0;
        storage_video_recovery = true;
      }
    };
    for (auto &slot : decoders)
      release_video_packets(slot);
    for (auto &slot : queued_runs)
      release_video_packets(slot);
    return queued_bytes(kind) <= limit - projected ? KIRINO_OK : refuse();
  }

  void record_packet_bytes(KirinoMediaKind kind, size_t bytes) {
    auto &peak = kind == KIRINO_MEDIA_AUDIO ? peak_audio_packet_bytes : peak_video_packet_bytes;
    peak = std::max(peak, bytes);
  }

  size_t measure_compressed_bytes(KirinoMediaKind kind, size_t *count) {
    auto total = queued_bytes(kind, count);
    const auto runs = kirino_demux_run_count(demux.get());
    for (size_t n = 0; n < runs; ++n) {
      KirinoDemuxRunView run{};
      KirinoDemuxRunBufferInfo info{};
      if (kirino_demux_run_at(demux.get(), n, &run) == KIRINO_OK && run.track.kind == kind &&
          kirino_demux_run_buffer_info(demux.get(), run.run_id, &info) == KIRINO_OK)
        total += info.buffered_bytes + info.configuration_bytes;
    }
    record_packet_bytes(kind, total);
    return total;
  }

  KirinoStatus recover_video_backlog() {
    auto *active = lane(KIRINO_MEDIA_VIDEO);
    auto chosen = std::find_if(queued_runs.rbegin(), queued_runs.rend(), [&](const auto &s) {
      return s.kind == KIRINO_MEDIA_VIDEO && same_identity(s.public_id, video_result.applied_track);
    });
    if (chosen == queued_runs.rend()) {
      if (!active)
        return exceed(KIRINO_APPLE_BUDGET_RECOVERY_TARGET, KIRINO_MEDIA_VIDEO);
      recover_video(*active);
      std::erase_if(queued_runs, [](auto &s) { return s.kind == KIRINO_MEDIA_VIDEO; });
      return KIRINO_OK;
    }
    DecoderSlot next = std::move(*chosen);
    if (active && active->ready)
      ++discarded_video_offers;
    remove_kind(KIRINO_MEDIA_VIDEO);
    auto status = start_run(next);
    if (status != KIRINO_OK)
      return status;
    recover_video(next);
    decoders.push_back(std::move(next));
    return KIRINO_OK;
  }

  KirinoStatus maintain_runs() {
    uint64_t late = 0;
    auto status = kirino_demux_retirement_late_bytes(demux.get(), &late);
    if (status != KIRINO_OK)
      return status;
    if (late > late_run_bytes)
      ++invalid_data;
    late_run_bytes = late;
    KirinoDemuxRunEnd end{};
    for (;;) {
      status = kirino_demux_poll_run_end(demux.get(), &end);
      if (status == KIRINO_AGAIN)
        break;
      if (status != KIRINO_OK)
        return status;
      ++work_revision;
      auto close = [&](DecoderSlot &slot) {
        if (slot.run_id == end.run_id)
          slot.input_closed = true;
      };
      for (auto &slot : decoders)
        close(slot);
      for (auto &slot : queued_runs)
        close(slot);
      if (end.reason == KIRINO_RUN_END_AMBIGUOUS_REUSE)
        ++invalid_data;
    }
    for (auto kind : {KIRINO_MEDIA_AUDIO, KIRINO_MEDIA_VIDEO}) {
      size_t count = 0;
      auto used = measure_compressed_bytes(kind, &count);
      const size_t limit = kind == KIRINO_MEDIA_AUDIO ? audio_packet_limit : video_packet_limit;
      const auto runs = kirino_demux_run_count(demux.get());
      if (kind == KIRINO_MEDIA_VIDEO && (used > limit || count > lane_packet_count)) {
        status = recover_video_backlog();
        if (status != KIRINO_OK)
          return status;
        used = measure_compressed_bytes(kind, &count);
      }
      if (used > limit || count > lane_packet_count)
        return lane_limit(kind, limit, used, 0, count, false);
      for (size_t n = 0; n < runs; ++n) {
        KirinoDemuxRunView run{};
        KirinoDemuxRunBufferInfo info{};
        if (kirino_demux_run_at(demux.get(), n, &run) != KIRINO_OK || run.track.kind != kind)
          continue;
        status = kirino_demux_run_buffer_info(demux.get(), run.run_id, &info);
        if (status != KIRINO_OK)
          return status;
        int64_t successor_offset = -1;
        for (const auto &s : decoders)
          if (s.run_id == run.run_id)
            successor_offset = s.successor_offset;
        for (const auto &s : queued_runs)
          if (s.run_id == run.run_id)
            successor_offset = s.successor_offset;
        if (info.retired && !info.sealing && !info.input_closed) {
          const bool successor = successor_offset >= 0 &&
                                 info.consumed_offset >= successor_offset &&
                                 info.consumed_offset - successor_offset >= 64 * 1024;
          const bool limited =
              info.acquisition_milliseconds >= audio_recovery_milliseconds ||
              (info.retirement_offset >= 0 && info.consumed_offset >= info.retirement_offset &&
               uint64_t(info.consumed_offset - info.retirement_offset) >= audio_recovery_bytes);
          if (successor || limited) {
            status = kirino_demux_seal_run(demux.get(), run.run_id);
            if (status != KIRINO_OK)
              return status;
            ++work_revision;
          }
        }
      }
    }
    return KIRINO_OK;
  }

  KirinoStatus promote_runs() {
    for (auto kind : {KIRINO_MEDIA_AUDIO, KIRINO_MEDIA_VIDEO}) {
      auto *active = lane(kind);
      const bool complete = active && active->ended && active->packets.empty() && !active->ready &&
                            !active->pending_conversion() &&
                            (kind != KIRINO_MEDIA_VIDEO || (!pending_pixel && (!kd || kd_ended)));
      // A lane opened from a catalog that signalling replaced before any of
      // its packets arrived has no run that could ever end.
      const auto &applied = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
      const bool superseded =
          active && !active->run_id && !same_identity(active->public_id, applied.applied_track);
      if (active && !complete && !superseded)
        continue;
      auto next = std::find_if(queued_runs.begin(), queued_runs.end(),
                               [=](const auto &s) { return s.kind == kind; });
      if (next == queued_runs.end())
        continue;
      if (active)
        std::replace(seek_pending_tracks.begin(), seek_pending_tracks.end(), active->id, next->id);
      std::erase_if(decoders, [=](auto &s) { return s.kind == kind; });
      auto status = start_run(*next);
      if (status != KIRINO_OK)
        return status;
      if (kind == KIRINO_MEDIA_VIDEO) {
        kd.reset();
        intervals.clear();
        kirino_apple_video_converter_reset(video_converter.get());
        kd_draining = kd_ended = kd_format_reset = false;
        kd_image.reset();
      }
      ++work_revision;
      decoders.push_back(std::move(*next));
      queued_runs.erase(next);
    }
    return KIRINO_OK;
  }

  KirinoStatus route(Packet packet) {
    const auto &view = *kirino_packet_view(packet.get());
    const auto *run = kirino_packet_run(packet.get());
    if (!run || (run->track.kind != KIRINO_MEDIA_AUDIO && run->track.kind != KIRINO_MEDIA_VIDEO))
      return KIRINO_OK;
    auto *slot = lane(run->track.kind);
    if (slot && !slot->run_id && same_identity(slot->public_id, run->track.id)) {
      bind_run(*slot, *run);
      KirinoDemuxRunBufferInfo info{};
      auto status = kirino_demux_run_buffer_info(demux.get(), run->run_id, &info);
      if (status != KIRINO_OK)
        return status;
      slot->input_closed = info.input_closed;
      KirinoDecodeFailure failure{};
      status = start_run(*slot, &failure);
      const auto &selection = run->track.kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
      if (selection.state == KIRINO_SELECTION_PENDING) {
        finish_pending_decoder(run->track.kind, status, failure);
        if (status != KIRINO_OK)
          return KIRINO_OK;
      }
      if (status != KIRINO_OK)
        return status;
    }
    DecoderSlot *target = slot && slot->run_id == run->run_id ? slot : nullptr;
    for (auto &s : queued_runs)
      if (s.run_id == run->run_id)
        target = &s;
    if (!target) {
      const auto &selection = run->track.kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
      if (selection.state != KIRINO_SELECTION_AVAILABLE ||
          !same_identity(selection.applied_track, run->track.id))
        return KIRINO_OK;
      if (queued_runs.size() >= 256)
        return exceed(KIRINO_APPLE_BUDGET_QUEUED_RUNS, run->track.kind, 256, queued_runs.size(), 1);
      KirinoDemuxRunBufferInfo info{};
      auto status = kirino_demux_run_buffer_info(demux.get(), run->run_id, &info);
      if (status != KIRINO_OK)
        return status;
      auto successor = [&](DecoderSlot &old) {
        if (old.kind == run->track.kind && old.run_id != run->run_id && old.successor_offset < 0)
          old.successor_offset = info.consumed_offset;
      };
      for (auto &s : decoders)
        successor(s);
      for (auto &s : queued_runs)
        successor(s);
      DecoderSlot next;
      bind_run(next, *run);
      next.input_closed = info.input_closed;
      next.media_revision = run->track.kind == KIRINO_MEDIA_AUDIO ? audio_revision : video_revision;
      next.minimum_offset = -1;
      queued_runs.push_back(std::move(next));
      target = &queued_runs.back();
    }
    const auto cost = packet_cost(packet.get());
    const auto limit =
        run->track.kind == KIRINO_MEDIA_VIDEO ? video_packet_limit : audio_packet_limit;
    size_t count = 0;
    auto used = measure_compressed_bytes(run->track.kind, &count);
    if (cost > limit || used > limit - cost || count >= lane_packet_count) {
      if (run->track.kind != KIRINO_MEDIA_VIDEO || cost > limit)
        return lane_limit(run->track.kind, limit, used, cost, count, true);
      auto status = recover_video_backlog();
      if (status != KIRINO_OK)
        return status;
      target = lane(KIRINO_MEDIA_VIDEO);
      if (target->run_id != run->run_id)
        return KIRINO_OK;
      count = 0;
      used = measure_compressed_bytes(KIRINO_MEDIA_VIDEO, &count);
      if (used > limit - cost || count >= lane_packet_count)
        return lane_limit(KIRINO_MEDIA_VIDEO, limit, used, cost, count, true);
    }
    target->packet_bytes += cost;
    target->packets.push_back(std::move(packet));
    record_packet_bytes(run->track.kind, used + cost);
    auto &peak_count =
        run->track.kind == KIRINO_MEDIA_AUDIO ? peak_audio_packet_count : peak_video_packet_count;
    peak_count = std::max(peak_count, count + 1);
    return KIRINO_OK;
  }

  KirinoStatus retain_offer(DecoderSlot &slot, KirinoAppleMedia *raw) {
    Media media(raw, kirino_apple_media_release);
    if (!media || media->view.byte_count > media_limit)
      return exceed(KIRINO_APPLE_BUDGET_FRAME_BYTES, slot.kind, media_limit, {},
                    media ? kirino::apple::LimitValue(media->view.byte_count) : std::nullopt);
    if (slot.needs_positioned_provenance && !media->clock)
      return KIRINO_AGAIN;
    const auto *video = lane(KIRINO_MEDIA_VIDEO);
    const bool primary =
        slot.kind == (video && video->decoder ? KIRINO_MEDIA_VIDEO : KIRINO_MEDIA_AUDIO);
    if (byte_target && seek_start.kind == KIRINO_APPLE_SEEK_PENDING) {
      const auto pos = media->view.source_position;
      if (!primary || pos.observation.source.value == 0 || pos.physical_offset < 0 ||
          uint64_t(pos.physical_offset) < *byte_target)
        return KIRINO_AGAIN;
      const auto pts = CMSampleBufferGetPresentationTimeStamp(media->sample);
      // An estimate that overshoots the time starts at its first sample.
      seek_target =
          CMTIME_IS_NUMERIC(seek_trim) && CMTimeCompare(seek_trim, pts) > 0 ? seek_trim : pts;
    }
    if (CMTIME_IS_NUMERIC(seek_target)) {
      auto pending = std::find(seek_pending_tracks.begin(), seek_pending_tracks.end(), slot.id);
      if (pending != seek_pending_tracks.end()) {
        const auto end = CMTimeAdd(CMSampleBufferGetPresentationTimeStamp(media->sample),
                                   CMSampleBufferGetDuration(media->sample));
        if (CMTimeCompare(end, seek_target) <= 0)
          return KIRINO_AGAIN;
        if (primary && seek_start.kind == KIRINO_APPLE_SEEK_PENDING) {
          auto pts = CMSampleBufferGetPresentationTimeStamp(media->sample);
          auto duration = CMSampleBufferGetDuration(media->sample);
          seek_start = {KIRINO_APPLE_SEEK_SAMPLE,
                        {pts.value, pts.timescale, media->view.epoch, true},
                        {duration.value, duration.timescale, media->view.epoch,
                         bool(CMTIME_IS_NUMERIC(duration))},
                        media->view.source_position,
                        slot.media_revision};
        }
        seek_pending_tracks.erase(pending);
        if (seek_pending_tracks.empty()) {
          seek_target = kCMTimeInvalid;
          input.limit = 0;
          if (byte_target && !demux->mmt)
            demux->io.end_byte_seek();
        }
      }
    }
    slot.needs_positioned_provenance = false;
    if (slot.kind == KIRINO_MEDIA_AUDIO)
      ++produced_audio_buffers;
    else
      ++produced_video_frames;
    slot.video_processing = media->view.video_processing;
    slot.ready = std::move(media);
    slot.sequence = ++sequence;
    ++work_revision;
    return KIRINO_OK;
  }

  bool drained(KirinoMediaKind kind) {
    auto *slot = lane(kind);
    const bool queued = std::any_of(queued_runs.begin(), queued_runs.end(),
                                    [=](const auto &s) { return s.kind == kind; });
    return !queued &&
           (!slot || (slot->ended && replay_packets.empty() && slot->packets.empty() &&
                      !slot->ready && !slot->pending_conversion() &&
                      (kind != KIRINO_MEDIA_VIDEO || (!pending_pixel && (!kd || kd_ended)))));
  }

  KirinoStatus advance(DecoderSlot &slot) {
    if (!slot.decoder || slot.ready)
      return KIRINO_AGAIN;
    if (slot.kind == KIRINO_MEDIA_VIDEO) {
      if (kd && !kd_ended) {
        KirinoAppleMedia *raw = nullptr;
        auto status = receive_kd(&raw);
        if (status == KIRINO_OK)
          return retain_offer(slot, raw);
        if (status != KIRINO_AGAIN && status != KIRINO_END)
          return status;
      }
      if (pending_pixel) {
        if (kd_format_reset) {
          if (!kd_draining) {
            auto status = kd_drain(kd.get());
            if (status != KD_OK && status != KD_END && status != KD_AGAIN)
              return kd_result(status);
            if (status != KD_AGAIN) {
              kd_draining = true;
              ++work_revision;
            }
          }
          if (!kd_ended)
            return KIRINO_AGAIN;
          kd_reset(kd.get(), pending_video.epoch);
          ++work_revision;
          intervals.clear();
          kd_format_reset = kd_draining = kd_ended = false;
        }
        if (intervals.size() >= kd_config.max_pending_frames)
          return KIRINO_AGAIN;
        auto status = kd_send(kd.get(), &pending_video);
        if (status == KD_UNSUPPORTED && !pending_retried) {
          pending_retried = kd_format_reset = true;
          ++work_revision;
          return KIRINO_AGAIN;
        }
        if (status != KD_OK)
          return kd_result(status, kd::input_bytes(pending_video.buffer));
        ++work_revision;
        intervals.push_back(pending_interval);
        CVPixelBufferRelease(pending_pixel);
        pending_pixel = nullptr;
        return KIRINO_OK;
      }
    }
    if (slot.telecine && slot.telecine->ready()) {
      auto picture = slot.telecine->front();
      KirinoAppleMedia *media = nullptr;
      auto status = convert(picture.first, slot.id, &media, picture.last ? &picture : nullptr);
      if (status == KIRINO_AGAIN && conversion_retry)
        return status;
      slot.telecine->pop();
      ++work_revision;
      if (status == KIRINO_OK)
        return retain_offer(slot, media);
      return status == KIRINO_AGAIN ? KIRINO_OK : status;
    }
    if (slot.conversion_pending) {
      KirinoAppleMedia *media = nullptr;
      auto status = convert(slot.conversion_pending.get(), slot.id, &media);
      if (status != KIRINO_AGAIN || !conversion_retry)
        slot.conversion_pending.reset();
      if (status == KIRINO_OK)
        return retain_offer(slot, media);
      return status;
    }
    using namespace kirino::apple;
    std::optional<uint64_t> payload_size;
    bool skip = false;
    if (!slot.packets.empty()) {
      const auto *packet_view = kirino_packet_view(slot.packets.front().get());
      if (!packet_view)
        return KIRINO_INVALID_DATA;
      skip = !slot.has_start && (packet_view->physical_offset < slot.minimum_offset ||
                                 (slot.needs_random_access && !packet_view->random_access));
      payload_size = skip ? 0 : packet_view->payload_size;
    }
    Frame frame(nullptr, kirino_frame_release);
    auto outcome = slot.codec_recovery.advance(
        payload_size, slot.input_closed || terminal != KIRINO_AGAIN,
        slot.kind == KIRINO_MEDIA_VIDEO ? video_recovery_bytes : audio_recovery_bytes,
        std::chrono::milliseconds(audio_recovery_milliseconds),
        [&](CodecOperation operation) -> CodecCallResult {
          if (demux->io.status() == KIRINO_CANCELLED)
            return {KIRINO_CANCELLED};
          if (operation == CodecOperation::send && skip)
            return {KIRINO_OK};
          const auto started = std::chrono::steady_clock::now();
          KirinoStatus status;
          switch (operation) {
          case CodecOperation::receive: {
            KirinoFrame *raw = nullptr;
            status = kirino_decoder_receive(slot.decoder.get(), &raw);
            frame.reset(raw);
            break;
          }
          case CodecOperation::send:
            slot.needs_random_access = false;
            slot.has_start = true;
            status = kirino_decoder_send(slot.decoder.get(), slot.packets.front().get());
            break;
          case CodecOperation::drain:
            status = kirino_decoder_drain(slot.decoder.get());
            break;
          }
          return {status, std::chrono::steady_clock::now() - started};
        });
    if (outcome.status == KIRINO_LIMIT) {
      if (const auto &bound = slot.codec_recovery.exceeded) {
        const auto reason = bound->bound == RecoveryBound::calls ? KIRINO_APPLE_CODEC_RECOVERY_CALLS
                            : bound->bound == RecoveryBound::bytes
                                ? KIRINO_APPLE_CODEC_RECOVERY_BYTES
                                : KIRINO_APPLE_CODEC_RECOVERY_MILLISECONDS;
        exceed(KIRINO_APPLE_BUDGET_CODEC_RECOVERY, slot.kind, bound->limit, bound->used, {},
               reason);
      } else {
        exceed(KIRINO_APPLE_BUDGET_DECODER, slot.kind, {}, {}, {},
               kirino_decoder_failure(slot.decoder.get()).reason);
      }
    }
    // A damaged packet or pressure on decoder image storage interrupts
    // acquisition. Release held inputs in order without losing a field.
    if (slot.telecine &&
        (outcome.status == KIRINO_INVALID_DATA ||
         (outcome.status == KIRINO_AGAIN && payload_size &&
          kirino_decoder_failure(slot.decoder.get()).reason == KIRINO_DECODE_RESOURCE_LIMIT))) {
      slot.telecine->finish();
      if (outcome.status == KIRINO_AGAIN && slot.telecine->ready())
        return KIRINO_OK;
    }
    switch (outcome.event) {
    case CodecEvent::frame: {
      ++work_revision;
      if (frame->clock && frame->clock->point.physical_offset < slot.membership_offset)
        frame->clock.reset();
      if (inverse_telecine && slot.kind == KIRINO_MEDIA_VIDEO) {
        if (!slot.telecine)
          slot.telecine = std::make_unique<InverseTelecine>();
        slot.telecine->push(std::move(frame), kd_config.max_pending_bytes);
        return KIRINO_OK;
      }
      KirinoAppleMedia *media = nullptr;
      auto converted = convert(frame.get(), slot.id, &media);
      if (converted == KIRINO_OK)
        return retain_offer(slot, media);
      if (converted == KIRINO_AGAIN && conversion_retry)
        slot.conversion_pending = std::move(frame);
      return converted;
    }
    case CodecEvent::packet:
      ++work_revision;
      slot.packet_bytes -= packet_cost(slot.packets.front().get());
      slot.packets.pop_front();
      return outcome.status;
    case CodecEvent::end:
      slot.ended = true;
      ++work_revision;
      if (slot.telecine && !slot.telecine->empty()) {
        slot.telecine->finish();
        return KIRINO_OK;
      }
      break;
    case CodecEvent::drain:
      ++work_revision;
      break;
    case CodecEvent::none:
      break;
    }
    if (outcome.status != KIRINO_OK && outcome.status != KIRINO_AGAIN &&
        outcome.status != KIRINO_END)
      return outcome.status;
    if (slot.kind == KIRINO_MEDIA_VIDEO && slot.ended && kd && !kd_draining) {
      auto status = kd_drain(kd.get());
      if (status == KD_OK || status == KD_END) {
        kd_draining = true;
        ++work_revision;
      } else if (status != KD_AGAIN)
        return kd_result(status);
    }
    return KIRINO_AGAIN;
  }

  // True while step waits in the demux for input. Only then may service() decode packets
  // that are already queued; a failure there is returned by the step after the read.
  bool reading_input = false;
  KirinoStatus serviced_failure = KIRINO_OK;

  KirinoStatus service(const KirinoAppleDemand &demand) {
    if (!reading_input)
      return KIRINO_UNSUPPORTED;
    if (serviced_failure != KIRINO_OK)
      return KIRINO_AGAIN;
    bool progress = false;
    for (auto kind : {KIRINO_MEDIA_AUDIO, KIRINO_MEDIA_VIDEO}) {
      auto *slot = lane(kind);
      if (!slot || slot->ready || !(kind == KIRINO_MEDIA_AUDIO ? demand.audio : demand.video))
        continue;
      auto status = advance(*slot);
      if (status != KIRINO_OK && status != KIRINO_AGAIN && status != KIRINO_END) {
        serviced_failure = status;
        return KIRINO_AGAIN;
      }
      progress |= status == KIRINO_OK;
    }
    return progress ? KIRINO_OK : KIRINO_AGAIN;
  }

  KirinoStatus step(const KirinoAppleDemand &demand) {
    initial_admission = false;
    position = demand.position;
    const auto started = std::chrono::steady_clock::now();
    const auto *initial_audio = lane(KIRINO_MEDIA_AUDIO), *initial_video = lane(KIRINO_MEDIA_VIDEO);
    const auto audio_sequence = initial_audio && initial_audio->ready ? initial_audio->sequence : 0;
    const auto video_sequence = initial_video && initial_video->ready ? initial_video->sequence : 0;
    static constexpr unsigned step_work_quantum = 256;
    for (unsigned work = 0; work < step_work_quantum; ++work) {
      if (demux->io.status() == KIRINO_CANCELLED)
        return KIRINO_CANCELLED;
      if (serviced_failure != KIRINO_OK)
        return std::exchange(serviced_failure, KIRINO_OK);
      if (storage_video_recovery) {
        storage_video_recovery = false;
        const auto recovered = recover_video_backlog();
        if (recovered != KIRINO_OK)
          return recovered;
      }
      auto run_status = maintain_runs();
      if (run_status != KIRINO_OK)
        return run_status;
      run_status = promote_runs();
      if (run_status != KIRINO_OK)
        return run_status;
      if (!replay_packets.empty()) {
        auto packet = std::move(replay_packets.front());
        replay_packets.pop_front();
        ++work_revision;
        for (auto &slot : decoders)
          if (slot.id == packet->view.track)
            slot.replay_bytes += packet_cost(packet.get());
        auto status = route(std::move(packet));
        if (status != KIRINO_OK)
          return status;
        continue;
      }
      bool progress = false;
      for (auto kind : {KIRINO_MEDIA_AUDIO, KIRINO_MEDIA_VIDEO}) {
        auto *slot = lane(kind);
        if (!slot || !(kind == KIRINO_MEDIA_AUDIO ? demand.audio : demand.video))
          continue;
        if (slot->recovering && position.valid && position.timescale > 0)
          slot->minimum_time = CMTimeMake(position.value, position.timescale);
        const bool uses_positioned_preroll_budget =
            !slot->recovering && opening->config.start_mode == KIRINO_APPLE_START_POSITIONED_DVR &&
            demux->mmt &&
            std::find(seek_pending_tracks.begin(), seek_pending_tracks.end(), slot->id) !=
                seek_pending_tracks.end();
        if ((slot->recovering || CMTIME_IS_NUMERIC(slot->minimum_time)) &&
            !slot->recovery_limited &&
            ((!uses_positioned_preroll_budget &&
              input.total - slot->alignment_offset + slot->replay_bytes >= audio_recovery_bytes) ||
             std::chrono::steady_clock::now() - slot->alignment_started >=
                 std::chrono::milliseconds(audio_recovery_milliseconds))) {
          if (slot->recovering) {
            slot->recovery_limited = true;
            ++video_recovery_limits;
          } else {
            remove_kind(kind);
            auto &result = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
            auto &revision = kind == KIRINO_MEDIA_AUDIO ? audio_revision : video_revision;
            result.applied_track = {};
            result.state = KIRINO_SELECTION_UNAVAILABLE;
            result.reason = KIRINO_SELECTION_ALIGNMENT_LIMIT;
            result.media_revision = ++revision;
            return KIRINO_AGAIN;
          }
        }
        if (slot->ready)
          continue;
        auto status = advance(*slot);
        if (status != KIRINO_OK && status != KIRINO_AGAIN && status != KIRINO_END)
          return status;
        progress |= status == KIRINO_OK;
        if (drained(kind) && CMTIME_IS_NUMERIC(slot->minimum_time) && !slot->recovering) {
          remove_kind(kind);
          auto &result = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
          auto &revision = kind == KIRINO_MEDIA_AUDIO ? audio_revision : video_revision;
          result.applied_track = {};
          result.state = KIRINO_SELECTION_UNAVAILABLE;
          result.reason = KIRINO_SELECTION_ALIGNMENT_LIMIT;
          result.media_revision = ++revision;
          return KIRINO_AGAIN;
        }
      }
      auto *audio = lane(KIRINO_MEDIA_AUDIO), *video = lane(KIRINO_MEDIA_VIDEO);
      if ((demand.audio && audio && audio->ready && audio->sequence != audio_sequence) ||
          (demand.video && video && video->ready && video->sequence != video_sequence))
        return KIRINO_OK;
      if (drained(KIRINO_MEDIA_AUDIO) && drained(KIRINO_MEDIA_VIDEO) && terminal != KIRINO_AGAIN)
        return terminal;
      if (progress)
        continue;
      const bool need_audio = demand.audio &&
                              (!audio || (!audio->ready && audio->packets.empty())) &&
                              (audio || audio_result.state == KIRINO_SELECTION_AVAILABLE);
      const bool need_video = demand.video &&
                              (!video || (!video->ready && video->packets.empty() &&
                                          !video->conversion_ready() && !pending_pixel)) &&
                              (video || video_result.state == KIRINO_SELECTION_AVAILABLE);
      if (!need_audio && !need_video)
        return KIRINO_AGAIN;
      if (terminal == KIRINO_AGAIN) {
        KirinoPacket *raw = nullptr;
        admission_limit = {};
        input.exceeded = {};
        reading_input = true;
        demux->preroll_read_milliseconds = seek_pending_tracks.empty() ? 0 : seek_read_milliseconds;
        auto status = kirino_demux_next(demux.get(), &raw);
        reading_input = false;
        if (status == KIRINO_LIMIT)
          classify_demux_limit();
        Packet packet(raw, kirino_packet_release);
        if (storage_video_recovery) {
          storage_video_recovery = false;
          const auto recovered = recover_video_backlog();
          if (recovered != KIRINO_OK)
            return recovered;
        }
        if (status == KIRINO_OK) {
          ++work_revision;
          if (packet_cost(raw) > replay_limit) {
            const auto *run = kirino_packet_run(raw);
            return exceed(KIRINO_APPLE_BUDGET_REPLAY_PACKET,
                          run ? run->track.kind : KIRINO_MEDIA_UNKNOWN, replay_limit, {},
                          packet_cost(raw));
          }
          kirino_packet_retain(raw);
          Packet observed(raw, kirino_packet_release);
          auto epoch = decode_config.epoch;
          auto updated = update_pipeline(packet);
          if (updated != KIRINO_OK)
            return updated;
          observe_rate(observed.get());
          remember(observed.get());
          if (packet) {
            observe_captions(packet.get());
            auto routed = route(std::move(packet));
            if (routed != KIRINO_OK)
              return routed;
          }
          if (epoch != decode_config.epoch)
            return KIRINO_AGAIN;
        } else if (status == KIRINO_END || status == KIRINO_IO_ERROR) {
          terminal = status;
          finish_pending_decoder(KIRINO_MEDIA_AUDIO, status);
          finish_pending_decoder(KIRINO_MEDIA_VIDEO, status);
          ++work_revision;
        } else
          return status;
      }
      if (std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(10))
        break;
    }
    return KIRINO_AGAIN;
  }

  kirino::timing::SeekRateScope rate_scope() {
    auto *primary = lane(KIRINO_MEDIA_VIDEO);
    if (!primary)
      primary = lane(KIRINO_MEDIA_AUDIO);
    kirino::timing::SeekRateScope scope{};
    if (common)
      scope.observation = kirino_media_catalog_view(common.get())->observation;
    scope.native_epoch = decode_config.epoch;
    if (catalog)
      scope.service_id = ts_service();
    if (primary) {
      scope.track = primary->public_id;
      scope.media_revision = primary->media_revision;
    }
    return scope;
  }

  void observe_rate(const KirinoPacket *packet) {
    const auto scope = rate_scope();
    const auto &view = *kirino_packet_view(packet);
    if (same_identity(view.track, scope.track))
      seek_rate.observe({scope, view.dts, view.pts, view.physical_offset});
  }

  void view(KirinoAppleStepView &out) {
    out = {};
    out.epoch = decode_config.epoch;
    const auto scope = rate_scope();
    const auto previous = seek_rate.snapshot().scope;
    if (scope.observation.source.value != previous.observation.source.value ||
        scope.observation.acquisition_epoch != previous.observation.acquisition_epoch ||
        scope.native_epoch != previous.native_epoch || scope.service_id != previous.service_id ||
        !same_identity(scope.track, previous.track) ||
        scope.media_revision != previous.media_revision)
      seek_rate.reset(scope);
    const auto rate = seek_rate.snapshot();
    out.seek_rate = {rate.revision,
                     scope.observation,
                     scope.native_epoch,
                     scope.service_id,
                     scope.track,
                     scope.media_revision,
                     false,
                     0,
                     0,
                     {},
                     -1};
    if (rate.value) {
      out.seek_rate.available = true;
      out.seek_rate.byte_delta = rate.value->byte_delta;
      out.seek_rate.interval_us = rate.value->interval_us;
      if (rate.value->anchor) {
        out.seek_rate.anchor_pts = rate.value->anchor->pts;
        out.seek_rate.anchor_offset = rate.value->anchor->physical_offset;
      }
    }
    out.input_bytes = input.total;
    out.video_overflows = video_overflows;
    out.produced_audio_buffers = produced_audio_buffers;
    out.produced_video_frames = produced_video_frames;
    out.discarded_video_offers = discarded_video_offers;
    out.invalid_data = invalid_data;
    out.video_recovery_limits = video_recovery_limits;
    out.epoch_start = epoch_start;
    if (seek_pending_tracks.empty() || seek_start.kind == KIRINO_APPLE_SEEK_END)
      out.seek_start = seek_start;
    out.pending_video_input = pending_pixel != nullptr ||
                              std::any_of(decoders.begin(), decoders.end(), [](const auto &slot) {
                                return slot.pending_conversion();
                              });
    out.kd_intervals = intervals.size();
    out.peak_audio_packet_count = peak_audio_packet_count;
    out.peak_video_packet_count = peak_video_packet_count;
    out.audio_drained = terminal != KIRINO_AGAIN && drained(KIRINO_MEDIA_AUDIO);
    out.video_drained = terminal != KIRINO_AGAIN && drained(KIRINO_MEDIA_VIDEO);
    out.audio_packet_bytes = measure_compressed_bytes(KIRINO_MEDIA_AUDIO, &out.audio_packet_count);
    out.video_packet_bytes = measure_compressed_bytes(KIRINO_MEDIA_VIDEO, &out.video_packet_count);
    out.peak_audio_packet_bytes = peak_audio_packet_bytes;
    out.peak_video_packet_bytes = peak_video_packet_bytes;
    for (const auto &slot : decoders) {
      auto &offer = slot.kind == KIRINO_MEDIA_AUDIO ? out.audio : out.video;
      if (!slot.ready)
        continue;
      offer.available = true;
      offer.sequence = slot.sequence;
      offer.media = slot.ready->view;
      auto pts = CMSampleBufferGetPresentationTimeStamp(slot.ready->sample),
           duration = CMSampleBufferGetDuration(slot.ready->sample);
      offer.pts = {pts.value, pts.timescale, out.epoch, CMTIME_IS_NUMERIC(pts) != 0};
      offer.duration = {duration.value, duration.timescale, out.epoch,
                        CMTIME_IS_NUMERIC(duration) != 0};
    }
  }
};

extern "C" KirinoStatus kirino_apple_worker_open_prepared(
    KirinoAppleOpenInput **slot, KirinoAnalysis *observer, const KirinoSource *time_source,
    const KirinoRecordingProbeConfig *time_probe, KirinoAppleWorker **out,
    KirinoDemuxOpenInfo *report, KirinoAppleFailureDetail *detail) {
  std::unique_ptr<KirinoAppleOpenInput> prepared(slot ? std::exchange(*slot, nullptr) : nullptr);
  if (detail)
    *detail = {KIRINO_APPLE_FAILURE_WORKER_OPEN};
  if (out)
    *out = nullptr;
  if (report) {
    *report = {};
    if (prepared) {
      kirino_input_info(prepared->input.get(), &report->input);
      report->selection = {{KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE},
                           {},
                           {report->input.source, 0}};
    }
  }
  bool deadline_expired = false;
  const auto preparation_state = [&](const KirinoAppleOpenInput &input) {
    const auto status = input.preparation_status();
    deadline_expired |= status == KIRINO_LIMIT && input.deadline_expired();
    return status;
  };
  const auto status = kirino::api::boundary([&] {
    if (!out || !prepared || !prepared->input)
      return KIRINO_INVALID_DATA;
    const auto preparation_status = preparation_state(*prepared);
    if (preparation_status != KIRINO_OK)
      return preparation_status;
    KirinoInputInfo info{};
    kirino_input_info(prepared->input.get(), &info);
    if (observer) {
      if (kirino_analysis_identity(observer) != prepared->input->identity)
        return KIRINO_SOURCE_CHANGED;
      if ((info.inner == KIRINO_INNER_TS) != (observer->ts() != nullptr))
        return KIRINO_UNSUPPORTED;
    }
    auto config = prepared->config;
    config.demux.observer = observer;
    config.time_probe_source = time_source;
    if (time_probe)
      config.time_probe = *time_probe;
    config.open_result = report;
    config.failure_result = detail;
    if (config.start_mode != KIRINO_APPLE_START_NORMAL &&
        config.start_mode != KIRINO_APPLE_START_RECORDING_SEEK &&
        config.start_mode != KIRINO_APPLE_START_POSITIONED_DVR)
      return KIRINO_INVALID_DATA;
    if (config.start_mode == KIRINO_APPLE_START_POSITIONED_DVR && !config.demux.dvr_clock)
      return KIRINO_INVALID_DATA;
    const auto method = kd_method(config.deinterlace);
    if (!method)
      return KIRINO_INVALID_DATA;
    auto worker = std::make_unique<KirinoAppleWorker>(std::move(prepared));
    worker->kd_config.method = *method;
    worker->inverse_telecine = config.deinterlace.inverse_telecine;
    KirinoAppleVideoConverter *converter = nullptr;
    auto converter_status = kirino_apple_video_converter_create(config.video_budget, &converter);
    if (converter_status != KIRINO_OK)
      return converter_status;
    worker->video_converter.reset(converter);
    worker->generation = config.worker_generation;
    if (config.caption_budget) {
      kirino_caption_budget_retain(config.caption_budget);
      worker->caption_budget.reset(config.caption_budget);
    }
    worker->commercial_detector = config.commercial_detector;
    worker->audio_recovery_bytes =
        config.demux.max_recovery_bytes ? config.demux.max_recovery_bytes : 8 * 1024 * 1024;
    if (config.max_video_recovery_bytes)
      worker->video_recovery_bytes = config.max_video_recovery_bytes;
    worker->audio_recovery_milliseconds =
        config.demux.max_recovery_milliseconds ? config.demux.max_recovery_milliseconds : 5000;
    if (config.max_video_packet_bytes > worker->video_packet_limit ||
        config.max_audio_packet_bytes > worker->audio_packet_limit ||
        config.max_packet_count > 4096 || config.max_kd_frames > 8 ||
        config.max_kd_bytes > 128 * 1024 * 1024)
      return KIRINO_LIMIT;
    if (config.max_video_packet_bytes)
      worker->video_packet_limit = config.max_video_packet_bytes;
    if (config.max_audio_packet_bytes)
      worker->audio_packet_limit = config.max_audio_packet_bytes;
    if (config.max_packet_count)
      worker->lane_packet_count = config.max_packet_count;
    if (config.max_kd_frames)
      worker->kd_config.max_pending_frames = config.max_kd_frames;
    if (config.max_kd_bytes)
      worker->kd_config.max_pending_bytes = config.max_kd_bytes;
    KirinoDemux *demux = nullptr;
    auto demux_config = config.demux;
    const auto ready = preparation_state(*worker->opening);
    if (ready != KIRINO_OK)
      return ready;
    demux_config.max_prepare_milliseconds = worker->opening->remaining();
    worker->parent_buffer_admission_context = demux_config.buffer_admission_context;
    worker->parent_buffer_admission = demux_config.buffer_admission;
    demux_config.buffer_admission_context = worker.get();
    demux_config.buffer_admission = [](void *context, KirinoMediaKind kind, uint64_t projected) {
      return static_cast<KirinoAppleWorker *>(context)->admit_storage(kind, projected);
    };
    auto status = kirino_demux_open_input(worker->opening->input.get(), &demux_config, &demux,
                                          config.open_result);
    const auto acquired = preparation_state(*worker->opening);
    if (status != KIRINO_OK) {
      // The demux watchdog cancels the underlying reader to interrupt I/O.
      // Preserve its timeout when that cancellation reaches the reader first.
      if (status == KIRINO_LIMIT && acquired == KIRINO_CANCELLED &&
          worker->opening->deadline_expired()) {
        deadline_expired = true;
        return KIRINO_LIMIT;
      }
      if (acquired == KIRINO_OK && status == KIRINO_LIMIT && config.failure_result) {
        kirino::apple::adopt(config.failure_result->limit, worker->admission_limit);
        kirino::apple::adopt(config.failure_result->limit, worker->input.exceeded);
      }
      return acquired == KIRINO_OK ? status : acquired;
    }
    worker->demux.reset(demux);
    if (acquired != KIRINO_OK)
      return acquired;
    worker->opening->input->reader.end();
    worker->input.limit = 0;
    worker->input.bytes = 0;
    if (config.time_probe_source) {
      auto probe = config.time_probe;
      const auto budget =
          std::min(probe.max_milliseconds ? probe.max_milliseconds
                                          : uint32_t(KIRINO_RECORDING_PROBE_MILLISECONDS),
                   worker->opening->remaining());
      if (budget) {
        probe.max_milliseconds = budget;
        const auto result = kirino_demux_probe_time_info(demux, config.time_probe_source, &probe);
        if (result == KIRINO_SOURCE_CHANGED || result == KIRINO_CANCELLED)
          return result;
      }
    }
    worker->opening->completion.complete();
    if (config.start_mode == KIRINO_APPLE_START_RECORDING_SEEK) {
      worker->seek_read_milliseconds = config.seek_read_milliseconds;
      demux->preroll_read_milliseconds = config.seek_read_milliseconds;
    }
    if (config.start_mode == KIRINO_APPLE_START_RECORDING_SEEK &&
        config.seek_target.kind == KIRINO_APPLE_SEEK_MEDIA_TIME) {
      // MMT has no media-time lookup; callers start it at an estimated byte
      // position and trim to the time.
      if (info.inner == KIRINO_INNER_MMT)
        return KIRINO_UNSUPPORTED;
      if (!config.seek_target.media_time.valid || config.seek_target.media_time.timescale <= 0 ||
          config.seek_target.media_time.value < 0)
        return KIRINO_INVALID_DATA;
      worker->seek_target =
          CMTimeMake(config.seek_target.media_time.value, config.seek_target.media_time.timescale);
      auto preroll =
          CMTimeSubtract(worker->seek_target, CMTimeMake(config.seek_preroll_milliseconds, 1000));
      if (CMTimeCompare(preroll, kCMTimeZero) < 0)
        preroll = kCMTimeZero;
      auto target = KirinoTime{preroll.value, preroll.timescale, 0, true};
      worker->input.limit =
          config.demux.max_recovery_bytes ? config.demux.max_recovery_bytes : 8 * 1024 * 1024;
      worker->input.bytes = 0;
      KirinoTime actual{};
      const auto seek_io = config.initialization_complete ? KirinoDemux::SeekIO::direct
                                                          : KirinoDemux::SeekIO::buffered;
      status = demux->seek(target, &actual, config.seek_lookup_milliseconds, seek_io);
      if (status != KIRINO_OK)
        return status;
      // Position lookup and forward preroll each retain their own read bound.
      worker->input.bytes = 0;
    }
    if (config.start_mode == KIRINO_APPLE_START_RECORDING_SEEK &&
        config.seek_target.kind == KIRINO_APPLE_SEEK_PHYSICAL_BYTE) {
      const auto &trim = config.seek_target.media_time;
      if (trim.valid) {
        if (trim.timescale <= 0 || trim.value < 0)
          return KIRINO_INVALID_DATA;
        worker->seek_trim = CMTimeMake(trim.value, trim.timescale);
      }
      status = demux->begin_byte_preroll(trim.valid ? config.seek_target.trim_read_bytes : 0,
                                         config.initialize_at_byte_seek, worker->input.limit);
      if (status != KIRINO_OK)
        return status;
      worker->input.bytes = 0;
      if (!config.initialize_at_byte_seek) {
        worker->byte_target = config.seek_target.physical_byte;
        KirinoByteSeekResult result{};
        status = kirino_demux_seek_byte(demux, *worker->byte_target, &result);
        if (status != KIRINO_OK)
          return status;
      }
    }
    if (config.start_mode == KIRINO_APPLE_START_POSITIONED_DVR) {
      const auto &clock = *config.demux.dvr_clock;
      if (clock.transport == KIRINO_DVR_TRANSPORT_TLV) {
        const auto &t = clock.tlv.target;
        if (!t.valid || t.timescale <= 0)
          return KIRINO_INVALID_DATA;
        worker->seek_target = CMTimeMake(t.value, t.timescale);
      } else {
        worker->seek_target = CMTimeMake(clock.target_pts90k, 90000);
      }
      worker->input.limit =
          config.demux.max_recovery_bytes ? config.demux.max_recovery_bytes : 8 * 1024 * 1024;
      // A TLV reader first rereads its full bootstrap (IP header context and
      // MPT) before the access point, which can span several megabytes.
      if (clock.transport == KIRINO_DVR_TRANSPORT_TLV &&
          clock.bootstrap_end > clock.bootstrap_begin &&
          clock.bootstrap_end - clock.bootstrap_begin <= UINT64_MAX - worker->input.limit)
        worker->input.limit += clock.bootstrap_end - clock.bootstrap_begin;
      worker->input.bytes = 0;
    }
    KirinoCatalog *catalog = nullptr;
    status = kirino_demux_catalog(demux, &catalog);
    if (status != KIRINO_OK)
      return status;
    worker->catalog.reset(catalog);
    auto view = kirino_catalog_view(catalog);
    auto decode_config = config.decode;
    decode_config.video_budget = config.video_budget;
    decode_config.epoch = view->epoch;
    worker->decode_config = decode_config;
    status = worker->refresh_common();
    if (status != KIRINO_OK)
      return status;
    status = make_decoders(*view, *kirino_media_catalog_view(worker->common.get()), decode_config,
                           worker->audio_command, 0, worker->audio_result, worker->video_command, 0,
                           worker->video_result, {}, worker->decoders);
    if (status != KIRINO_OK)
      return status;
    if (config.start_mode == KIRINO_APPLE_START_POSITIONED_DVR)
      for (auto &slot : worker->decoders)
        slot.needs_positioned_provenance = true;
    worker->reset_captions();
    if (config.start_mode != KIRINO_APPLE_START_NORMAL) {
      for (const auto &slot : worker->decoders)
        if (slot.decoder)
          worker->seek_pending_tracks.push_back(slot.id);
    } else {
      for (auto &slot : worker->decoders)
        slot.minimum_offset = -1;
    }
    *out = worker.release();
    return KIRINO_OK;
  });
  if (report && deadline_expired)
    report->input.end_reason = KIRINO_INPUT_END_DEADLINE;
  if (detail)
    detail->primary_status = status;
  return status;
}

extern "C" KirinoMediaCatalog *kirino_apple_worker_media_catalog(const KirinoAppleWorker *worker) {
  if (!worker)
    return nullptr;
  kirino_media_catalog_retain(worker->common.get());
  return worker->common.get();
}

extern "C" KirinoStatus kirino_apple_worker_step(KirinoAppleWorker *worker,
                                                 const KirinoAppleDemand *demand,
                                                 KirinoAppleStepView *out) {
  if (out) {
    *out = {};
    out->failure.operation = KIRINO_APPLE_FAILURE_WORKER_STEP;
    out->failure.primary_status = KIRINO_INVALID_DATA;
  }
  if (!worker || !demand || !out)
    return KIRINO_INVALID_DATA;
  auto result = kirino::api::boundary([&] {
    const auto before_work = worker->work_revision;
    worker->failure = {};
    worker->limit = {};
    auto status = kirino::api::boundary([&] { return worker->step(*demand); });
    if (status == KIRINO_END && worker->byte_target &&
        worker->seek_start.kind == KIRINO_APPLE_SEEK_PENDING)
      worker->seek_start.kind = KIRINO_APPLE_SEEK_END;
    if (status == KIRINO_INVALID_DATA)
      ++worker->invalid_data;
    auto metadata = kirino::api::boundary([&] { return worker->refresh_common(); });
    worker->view(*out);
    out->did_work = worker->work_revision != before_work;
    out->failure = worker->failure;
    const auto result = kirino_apple_record_step_failure(status, metadata, &out->failure);
    if (result == KIRINO_LIMIT)
      worker->exceed(KIRINO_APPLE_BUDGET_DEMUX, KIRINO_MEDIA_UNKNOWN);
    out->failure.limit = result == KIRINO_LIMIT ? worker->limit : KirinoAppleLimitDetail{};
    return result;
  });
  if (!out->failure.metadata_valid)
    out->failure.primary_status = result;
  return result;
}

extern "C" KirinoStatus kirino_apple_worker_service(KirinoAppleWorker *worker,
                                                    const KirinoAppleDemand *demand,
                                                    KirinoAppleStepView *out) {
  if (!worker || !demand || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto status = worker->service(*demand);
    worker->view(*out);
    return status;
  });
}

extern "C" KirinoStatus kirino_apple_worker_receive(KirinoAppleWorker *worker, KirinoMediaKind kind,
                                                    uint64_t sequence, KirinoAppleMedia **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!worker || (kind != KIRINO_MEDIA_AUDIO && kind != KIRINO_MEDIA_VIDEO))
    return KIRINO_INVALID_DATA;
  auto *slot = worker->lane(kind);
  if (!slot || !slot->ready || slot->sequence != sequence)
    return KIRINO_AGAIN;
  *out = slot->ready.release();
  return KIRINO_OK;
}

extern "C" void kirino_apple_worker_destroy(KirinoAppleWorker *worker) { delete worker; }

extern "C" size_t kirino_apple_worker_caption_count(const KirinoAppleWorker *w) {
  return w ? w->caption_stores.size() : 0;
}

extern "C" KirinoAppleCaptions *kirino_apple_worker_caption_at(const KirinoAppleWorker *w,
                                                               size_t n) {
  auto *c = w && n < w->caption_stores.size() ? w->caption_stores[n].handle.get() : nullptr;
  kirino_apple_captions_retain(c);
  return c;
}

extern "C" uint64_t kirino_apple_worker_caption_revision(const KirinoAppleWorker *worker) {
  return worker ? worker->caption_store_revision : 0;
}

extern "C" uint64_t kirino_apple_worker_media_catalog_revision(const KirinoAppleWorker *worker) {
  return worker && worker->common ? kirino_media_catalog_view(worker->common.get())->revision : 0;
}

static KirinoStatus select_track(KirinoAppleWorker *worker,
                                 const KirinoAudioSelectionCommand *command,
                                 KirinoSelectionResult *out, KirinoMediaKind kind) {
  if (!worker || !command || !out || command->mode < KIRINO_SELECT_AUTOMATIC ||
      command->mode > KIRINO_SELECT_UNAVAILABLE ||
      (command->dual_mono != KIRINO_AAC_DEFAULT && command->dual_mono != KIRINO_AAC_MAIN &&
       command->dual_mono != KIRINO_AAC_SUB) ||
      command->output < KIRINO_APPLE_AUDIO_DIRECT || command->output > KIRINO_APPLE_AUDIO_STEREO)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto &common = *kirino_media_catalog_view(worker->common.get());
    if (command->source.value != common.source.value)
      return KIRINO_INVALID_DATA;
    const auto &catalog = *kirino_catalog_view(
        worker->replacement ? worker->replacement->catalog.get() : worker->catalog.get());
    auto &revision = kind == KIRINO_MEDIA_AUDIO ? worker->audio_revision : worker->video_revision;
    auto &intent = kind == KIRINO_MEDIA_AUDIO ? worker->audio_command : worker->video_command;
    if (command->revision == intent.revision && command->mode == intent.mode &&
        same_identity(command->track, intent.track) && command->dual_mono == intent.dual_mono &&
        command->output == intent.output) {
      *out = kind == KIRINO_MEDIA_AUDIO ? worker->audio_result : worker->video_result;
      return KIRINO_OK;
    }
    KirinoSelectionResult result{};
    auto track = choose_track(catalog, common, *command, kind, result);
    auto &slots = worker->replacement ? worker->replacement->decoders : worker->decoders;
    auto slot =
        std::find_if(slots.begin(), slots.end(), [=](const auto &s) { return s.kind == kind; });
    auto current = std::find_if(worker->decoders.begin(), worker->decoders.end(),
                                [=](const auto &s) { return s.kind == kind; });
    const auto *active = slot != slots.end()                 ? &*slot
                         : current != worker->decoders.end() ? &*current
                                                             : nullptr;
    bool unchanged = track && active && same_identity(result.applied_track, active->public_id) &&
                     (kind != KIRINO_MEDIA_AUDIO ||
                      (intent.dual_mono == command->dual_mono && intent.output == command->output));
    DecoderSlot next;
    auto config = worker->decode_config;
    config.epoch = catalog.epoch;
    config.aac_selection = command->dual_mono;
    if (unchanged && !active->decoder) {
      decoder_selection_failure(result, KIRINO_AGAIN);
      result.state = KIRINO_SELECTION_PENDING;
    }
    if (!unchanged) {
      ++revision;
      worker->remove_kind(kind);
      if (track) {
        if (!create_slot(*track, common, config, revision, next, result))
          track = nullptr;
        if (track && worker->initial_admission && !CMTIME_IS_NUMERIC(worker->seek_target))
          next.minimum_offset = -1;
        if (track && command->position.valid && command->position.timescale > 0)
          next.minimum_time = CMTimeMake(command->position.value, command->position.timescale);
      }
      if (track) {
        next.alignment_offset = worker->input.total;
        next.alignment_started = std::chrono::steady_clock::now();
        next.needs_random_access = kind == KIRINO_MEDIA_VIDEO;
        auto replayed = worker->replay_for(next, command->position);
        if (!replayed) {
          result.state = KIRINO_SELECTION_UNAVAILABLE;
          result.reason = KIRINO_SELECTION_ALIGNMENT_LIMIT;
          result.applied_track = {};
          result.decoder_status = KIRINO_OK;
          result.decoder_failure = {};
          track = nullptr;
        }
        if (track)
          slots.push_back(std::move(next));
      }
    }
    intent = *command;
    if (result.state == KIRINO_SELECTION_PENDING)
      result.applied_revision = kind == KIRINO_MEDIA_AUDIO ? worker->audio_result.applied_revision
                                                           : worker->video_result.applied_revision;
    if (kind == KIRINO_MEDIA_AUDIO)
      worker->decode_config.aac_selection = command->dual_mono;
    result.media_revision = revision;
    (kind == KIRINO_MEDIA_AUDIO ? worker->audio_result : worker->video_result) = result;
    if (worker->replacement)
      (kind == KIRINO_MEDIA_AUDIO ? worker->replacement->audio_result
                                  : worker->replacement->video_result) = result;
    *out = result;
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_apple_worker_select_audio(KirinoAppleWorker *w,
                                                         const KirinoAudioSelectionCommand *c,
                                                         KirinoSelectionResult *r) {
  return select_track(w, c, r, KIRINO_MEDIA_AUDIO);
}

extern "C" KirinoStatus kirino_apple_worker_select_video(KirinoAppleWorker *w,
                                                         const KirinoVideoSelectionCommand *c,
                                                         KirinoSelectionResult *r) {
  if (!c)
    return KIRINO_INVALID_DATA;
  KirinoAudioSelectionCommand request{c->mode,
                                      c->source,
                                      c->track,
                                      KIRINO_AAC_DEFAULT,
                                      c->revision,
                                      c->position,
                                      c->unavailable_reason};
  return select_track(w, &request, r, KIRINO_MEDIA_VIDEO);
}

extern "C" void kirino_apple_worker_video_selection(const KirinoAppleWorker *w,
                                                    KirinoSelectionResult *out) {
  if (out)
    *out = w ? w->video_result : KirinoSelectionResult{};
}

extern "C" void kirino_apple_worker_audio_selection(const KirinoAppleWorker *worker,
                                                    KirinoSelectionResult *out) {
  if (out)
    *out = worker ? worker->audio_result : KirinoSelectionResult{};
}

extern "C" bool kirino_apple_worker_waiting_for_selection(const KirinoAppleWorker *worker) {
  return worker && worker->decoders.empty() &&
         (!worker->replacement || worker->replacement->decoders.empty());
}

extern "C" void kirino_apple_worker_suspend_read_deadline(KirinoAppleWorker *worker,
                                                          bool suspended) {
  if (!worker)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (suspended && !worker->deadline_suspended)
    worker->suspended_at = now;
  if (!suspended && worker->deadline_suspended) {
    const auto duration = now - worker->suspended_at;
    for (auto &slot : worker->decoders)
      if (CMTIME_IS_NUMERIC(slot.minimum_time))
        slot.alignment_started += duration;
  }
  worker->deadline_suspended = suspended;
  kirino_demux_suspend_read_deadline(worker->demux.get(), suspended);
}

extern "C" const KirinoAppleMediaView *kirino_apple_media_view(const KirinoAppleMedia *media) {
  return media ? &media->view : nullptr;
}

extern "C" CMSampleBufferRef kirino_apple_media_sample(const KirinoAppleMedia *media) {
  return media ? media->sample : nullptr;
}

extern "C" void kirino_apple_media_release(KirinoAppleMedia *media) {
  if (media && media->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete media;
}

extern "C" void kirino_apple_media_retain(KirinoAppleMedia *media) {
  if (media)
    media->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" KirinoStatus
kirino_apple_media_program_projection(const KirinoAppleMedia *media, const KirinoSISnapshot *si,
                                      const KirinoClockSnapshot *clock, KirinoServiceID service,
                                      uint64_t presentation, KirinoTime time,
                                      KirinoProgramProjection **out) {
  if (out)
    *out = nullptr;
  if (!media || !si || !clock || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto pts = CMSampleBufferGetPresentationTimeStamp(media->sample);
    const auto duration = CMSampleBufferGetDuration(media->sample);
    auto evidence = kirino::timing::bind_media_clock(
        media->clock, {pts.value, pts.timescale, media->view.epoch, CMTIME_IS_NUMERIC(pts) != 0},
        {duration.value, duration.timescale, media->view.epoch, CMTIME_IS_NUMERIC(duration) != 0},
        media->view.epoch, presentation);
    auto stamp = kirino::timing::evidence_stamp(evidence);
    stamp.time = time;
    return kirino_program_project(si, clock, service, stamp, out);
  });
}

extern "C" size_t kirino_apple_worker_playback_statistics(KirinoAppleWorker *worker,
                                                          KirinoApplePlaybackStatistics *out,
                                                          KirinoTrackBitrate *bitrates,
                                                          size_t capacity) {
  if (!out)
    return 0;
  *out = {};
  if (!worker || !worker->common)
    return 0;
  const auto &catalog = *kirino_media_catalog_view(worker->common.get());
  out->service = catalog.selected_service;
  out->observation = catalog.observation;
  out->epoch = worker->decode_config.epoch;
  out->catalog_revision = catalog.revision;
  if (const auto *slot = worker->lane(KIRINO_MEDIA_AUDIO)) {
    out->audio_revision = slot->media_revision;
    kirino_decoder_format(slot->decoder.get(), &out->audio);
  }
  if (const auto *slot = worker->lane(KIRINO_MEDIA_VIDEO)) {
    out->video_revision = slot->media_revision;
    kirino_decoder_format(slot->decoder.get(), &out->video);
    out->video_processing = slot->video_processing;
  }
  return kirino_demux_track_bitrates(worker->demux.get(), bitrates, capacity);
}

extern "C" void kirino_apple_worker_time_info(const KirinoAppleWorker *worker,
                                              KirinoRecordingTimeInfo *out) {
  kirino_demux_time_info(worker ? worker->demux.get() : nullptr, out);
}

extern "C" void kirino_apple_worker_input_info(const KirinoAppleWorker *worker,
                                               KirinoInputInfo *out) {
  kirino_demux_input_info(worker ? worker->demux.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_apple_worker_query_analysis(const KirinoAppleWorker *worker,
                                                           KirinoAcquisitionSummary *out) {
  return kirino_demux_query_analysis(worker ? worker->demux.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_apple_worker_analysis_snapshot(KirinoAppleWorker *worker,
                                                              uint32_t flags,
                                                              KirinoSISnapshot **out) {
  return kirino_demux_analysis_snapshot(worker ? worker->demux.get() : nullptr, flags, out);
}

extern "C" KirinoStatus kirino_apple_worker_clock_snapshot(KirinoAppleWorker *worker,
                                                           KirinoClockSnapshot **out) {
  return kirino_demux_clock_snapshot(worker ? worker->demux.get() : nullptr, out);
}

struct KirinoOwnedClockProof {
  std::shared_ptr<const KirinoClockEvidence> clock;
  KirinoTime pts{}, duration{};
  KirinoTrackID track{};
  uint64_t native = 0;
  kirino::timing::ClockReservation reservation;
};

extern "C" KirinoStatus kirino_apple_media_detach_clock_proof(const KirinoAppleMedia *m,
                                                              KirinoOwnedClockProof **out) {
  if (out)
    *out = nullptr;
  if (!m || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    if (!m->clock)
      return KIRINO_OK;
    auto allocation = kirino::timing::reserve_clock(
        m->clock->budget,
        {0, 0, sizeof(KirinoOwnedClockProof) + kirino::timing::clock_allocation_overhead, 0});
    auto p = std::make_unique<KirinoOwnedClockProof>();
    p->reservation = std::move(allocation);
    p->clock = m->clock;
    auto pts = CMSampleBufferGetPresentationTimeStamp(m->sample),
         dur = CMSampleBufferGetDuration(m->sample);
    p->native = m->view.epoch;
    p->track = m->view.track_id;
    p->pts = {pts.value, pts.timescale, p->native, CMTIME_IS_NUMERIC(pts) != 0};
    p->duration = {dur.value, dur.timescale, p->native, CMTIME_IS_NUMERIC(dur) != 0};
    *out = p.release();
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_owned_clock_proof_source_position(const KirinoOwnedClockProof *p,
                                                                 KirinoDVRSourcePosition *out) {
  if (!p || !out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!p->clock)
    return KIRINO_UNSUPPORTED;
  const auto &point = p->clock->point;
  if (point.kind == KIRINO_TRANSPORT_MMT) {
    if (!point.observation.source.value || !point.observation.acquisition_epoch || !p->pts.valid ||
        p->pts.timescale <= 0)
      return KIRINO_UNSUPPORTED;
    out->raw_observation = point.observation;
    out->transport = KIRINO_DVR_TRANSPORT_TLV;
    out->tlv_raw_offset = point.physical_offset;
    out->tlv_time = p->pts;
    return KIRINO_OK;
  }
  const auto &root = p->clock->origin ? p->clock->origin : p->clock;
  if (root->point.kind != KIRINO_TRANSPORT_TS)
    return KIRINO_UNSUPPORTED;
  if (!root->point.observation.source.value || !root->point.observation.acquisition_epoch ||
      !root->ts().sid)
    return KIRINO_UNSUPPORTED;
  out->raw_observation = root->point.observation;
  out->ts_service_id = root->ts().sid;
  out->pes_offset = root->point.physical_offset;
  out->raw_pts90k = root->ts().raw_pts;
  return KIRINO_OK;
}

extern "C" void kirino_owned_clock_proof_release(KirinoOwnedClockProof *p) { delete p; }

extern "C" KirinoStatus
kirino_owned_clock_proof_project(const KirinoOwnedClockProof *p, const KirinoSISnapshot *si,
                                 const KirinoClockPublication *c, KirinoServiceID service,
                                 KirinoTrackID track, uint64_t native, uint64_t presentation,
                                 KirinoTime time, KirinoProgramProjection **out) {
  if (out)
    *out = nullptr;
  if (!p || !out || !si || !c)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto evidence =
        (p->native == native && p->track.value == track.value &&
         p->track.source.value == track.source.value)
            ? kirino::timing::bind_media_clock(p->clock, p->pts, p->duration, native, presentation)
            : nullptr;
    auto stamp = kirino::timing::evidence_stamp(evidence);
    stamp.time = time;
    // Scope mismatches cannot turn into a valid numeric-only stamp.
    if (!evidence) {
      stamp.native_epoch = native;
      stamp.presentation_epoch = presentation;
    }
    return kirino_program_project_publication(si, c, service, stamp, out);
  });
}

extern "C" KirinoStatus kirino_apple_worker_mmt_timeline_origin(KirinoAppleWorker *w,
                                                                int64_t *out) {
  if (out)
    *out = 0;
  if (!w || !w->demux)
    return KIRINO_INVALID_DATA;
  return kirino_demux_mmt_timeline_origin(w->demux.get(), out);
}

extern "C" KirinoStatus kirino_apple_worker_clock_publication(KirinoAppleWorker *w,
                                                              KirinoClockPublication **out) {
  return kirino_demux_clock_publication(w ? w->demux.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_apple_worker_set_broadcast(KirinoAppleWorker *worker,
                                                          KirinoBroadcast *collector,
                                                          const KirinoBroadcastRequest *request) {
  return kirino_demux_set_broadcast(worker ? worker->demux.get() : nullptr, collector, request);
}

extern "C" KirinoStatus
kirino_owned_clock_proof_broadcast(const KirinoOwnedClockProof *p, const KirinoSISnapshot *si,
                                   const KirinoClockPublication *clock, KirinoServiceID service,
                                   KirinoTrackID track, uint64_t native, uint64_t presentation,
                                   KirinoTime time, KirinoBroadcastPresentedClock *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!p || !p->clock || p->clock->point.kind != KIRINO_TRANSPORT_TS)
    return KIRINO_UNSUPPORTED;
  KirinoProgramProjection *raw = nullptr;
  auto status = kirino_owned_clock_proof_project(p, si, clock, service, track, native, presentation,
                                                 time, &raw);
  if (status != KIRINO_OK)
    return status;
  Owned<KirinoProgramProjection, kirino_program_projection_release> projection(
      raw, kirino_program_projection_release);
  const auto *v = kirino_program_projection_view(raw);
  int64_t requested = 0, delta = 0, source = 0;
  if (!p || !v || !v->valid_begin.valid || !v->valid_end.valid || !time.valid ||
      time.timescale <= 0 ||
      !kirino::time::rescale_to_microseconds(time.value, {1, uint32_t(time.timescale)},
                                             requested) ||
      requested < v->valid_begin.value || requested > v->valid_end.value ||
      !kirino::timing::checked_add(requested, p->clock->clock_offset_us, source) ||
      !kirino::timing::checked_sub(
          source, (p->clock->origin ? p->clock->origin : p->clock)->point.stamp.time.value, delta))
    return KIRINO_OK;
  int64_t delta_ticks = 0;
  if (!kirino::time::rescale_to_microseconds(delta, {9, 100000000}, delta_ticks))
    return KIRINO_OK;
  out->observation = v->observation;
  out->service = service;
  out->source_offset = p->clock->point.physical_offset;
  out->stc_90khz = (p->clock->ts().raw_pts + uint64_t(delta_ticks)) & ((uint64_t(1) << 33) - 1);
  auto interval =
      std::lower_bound(clock->intervals.begin(), clock->intervals.end(), v->interval_id,
                       [](const auto &item, uint64_t id) { return item->state.view.id < id; });
  if (interval != clock->intervals.end() && (*interval)->state.view.id == v->interval_id)
    out->interval_first_pcr_offset = (*interval)->state.view.value.ts.first_pcr_offset;
  out->recording_origin_proven = v->source_origin_proven;
  if (v->source_origin_proven && clock->recording_origin.media_origin.valid) {
    int64_t elapsed = 0;
    if (kirino::timing::checked_sub(source, clock->recording_origin.media_origin.value, elapsed))
      out->recording_position = kirino::timing::micros(elapsed);
  }
  out->utc_lower = v->utc_lower;
  out->utc_upper = v->utc_upper;
  if (v->present)
    out->program_start_utc = v->present->start_time;
  out->recording_start = clock->recording_origin;
  out->valid = true;
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_owned_clock_proof_mmt_application(
    const KirinoOwnedClockProof *p, const KirinoMMTApplicationSnapshot *snapshot,
    const KirinoClockPublication *clock, KirinoServiceID service, KirinoTrackID track,
    uint64_t native, uint64_t presentation, KirinoTime time, KirinoMMTApplicationProjection **out) {
  if (out)
    *out = nullptr;
  if (!p || !snapshot || !clock || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto evidence =
        (p->native == native && p->track.value == track.value &&
         p->track.source.value == track.source.value)
            ? kirino::timing::bind_media_clock(p->clock, p->pts, p->duration, native, presentation)
            : nullptr;
    auto stamp = kirino::timing::evidence_stamp(evidence);
    stamp.time = time;
    if (!evidence) {
      stamp.native_epoch = native;
      stamp.presentation_epoch = presentation;
    }
    return kirino_mmt_application_project(snapshot, clock, service, stamp, out);
  });
}
