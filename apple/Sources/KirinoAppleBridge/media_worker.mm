// SPDX-License-Identifier: MPL-2.0
#include "KirinoMediaWorker.h"
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "demux/demux_internal.hpp"
#include "kirino_deinterlace.h"
#include "timing/clock_map.hpp"
#import <Foundation/Foundation.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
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

struct DecoderSlot {
  Owned<KirinoDecoder, kirino_decoder_destroy> decoder{nullptr, kirino_decoder_destroy};
  int32_t id;
  KirinoTrackID public_id{};
  uint64_t media_revision = 0;
  CMTime minimum_time = kCMTimeInvalid;
  uint64_t alignment_offset = 0, replay_bytes = 0;
  std::chrono::steady_clock::time_point alignment_started{};
  bool needs_random_access = false;
  int64_t minimum_offset = -1;
  bool has_start = false;
  KirinoMediaKind kind;
  KirinoCodec codec;
  int32_t time_base_num, time_base_den;
  bool drain_sent = false, ended = false;
};

struct PipelineReplacement {
  Owned<KirinoCatalog, kirino_catalog_release> catalog{nullptr, kirino_catalog_release};
  std::vector<DecoderSlot> decoders;
  Packet first{nullptr, kirino_packet_release};
  std::vector<int32_t> preserved;
  bool video_changed = false;
  KirinoSelectionResult audio_result{}, video_result{};
};

static KirinoTrackID track_identity(const KirinoMediaCatalogView &catalog, uint16_t service,
                                    int32_t pid) {
  for (size_t i = 0; i < catalog.track_count; ++i) {
    const auto &t = catalog.tracks[i];
    if (t.format == KIRINO_TRACK_FORMAT_TS && t.ts.service_id == service && t.ts.pid == pid)
      return t.id;
  }
  return {};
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
    if (track.service_id != catalog.selected_service_id || track.kind != kind)
      continue;
    auto id = track_identity(common, track.service_id, track.track_id);
    auto metadata = common_track(common, id);
    if (command.mode == KIRINO_SELECT_SPECIFIED && !same_identity(command.track, id))
      continue;
    if (!metadata ||
        (kind == KIRINO_MEDIA_AUDIO
             ? track.codec != KIRINO_CODEC_AAC
             : track.codec != KIRINO_CODEC_MPEG2VIDEO && track.codec != KIRINO_CODEC_H264) ||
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
    result.applied_track = track_identity(common, chosen->service_id, chosen->track_id);
    result.state = KIRINO_SELECTION_AVAILABLE;
    result.reason = KIRINO_SELECTION_NO_REASON;
  }
  return chosen;
}

static KirinoStatus create_slot(const KirinoTrackView &track, const KirinoMediaCatalogView &common,
                                KirinoDecodeConfig config, uint64_t revision, DecoderSlot &slot) {
  auto identity = track_identity(common, track.service_id, track.track_id);
  auto metadata = common_track(common, identity);
  if (!identity.value || !metadata)
    return KIRINO_INVALID_DATA;
  if (metadata->observed_offset > uint64_t(INT64_MAX))
    return KIRINO_LIMIT;
  KirinoDecoder *decoder = nullptr;
  auto status = kirino_decoder_create(&track, &config, &decoder);
  if (status != KIRINO_OK)
    return status;
  slot.decoder.reset(decoder);
  slot.id = track.track_id;
  slot.public_id = identity;
  slot.minimum_offset = int64_t(metadata->observed_offset);
  slot.media_revision = revision;
  slot.kind = track.kind;
  slot.codec = track.codec;
  slot.time_base_num = track.time_base_num;
  slot.time_base_den = track.time_base_den;
  return KIRINO_OK;
}

static KirinoStatus
make_decoders(const KirinoCatalogView &catalog, const KirinoMediaCatalogView &common,
              KirinoDecodeConfig config, const KirinoAudioSelectionCommand &audio,
              uint64_t audio_revision, KirinoSelectionResult &audio_result,
              const KirinoAudioSelectionCommand &video, uint64_t video_revision,
              KirinoSelectionResult &video_result, const std::vector<DecoderSlot> &previous,
              std::vector<DecoderSlot> &out, std::vector<int32_t> *preserved = nullptr) {
  config.epoch = catalog.epoch;
  config.aac_selection = audio.dual_mono;
  for (auto kind : {KIRINO_MEDIA_VIDEO, KIRINO_MEDIA_AUDIO}) {
    auto old = std::find_if(previous.begin(), previous.end(),
                            [=](const auto &slot) { return slot.kind == kind; });
    auto &result = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
    const auto &command = kind == KIRINO_MEDIA_AUDIO ? audio : video;
    const auto media_revision = kind == KIRINO_MEDIA_AUDIO ? audio_revision : video_revision;
    auto chosen = choose_track(catalog, common, command, kind, result);
    if (!chosen)
      continue;
    const auto identity = track_identity(common, chosen->service_id, chosen->track_id);
    if (preserved && old != previous.end() && old->id == chosen->track_id &&
        same_identity(old->public_id, identity) && old->codec == chosen->codec &&
        old->time_base_num == chosen->time_base_num &&
        old->time_base_den == chosen->time_base_den) {
      preserved->push_back(old->id);
      continue;
    }
    DecoderSlot slot;
    auto status = create_slot(*chosen, common, config, media_revision, slot);
    if (status != KIRINO_OK) {
      result.state = KIRINO_SELECTION_UNAVAILABLE;
      result.reason = KIRINO_SELECTION_UNSUPPORTED;
      result.applied_track = {};
      continue;
    }
    out.push_back(std::move(slot));
  }
  return KIRINO_OK;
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

struct VideoInterval {
  CMTime start, end;
  int32_t track;
  uint64_t format;
  KirinoTrackID identity;
  uint64_t revision;
  std::shared_ptr<const KirinoClockEvidence> clock;
};

struct MeteredSource {
  KirinoSource original{};
  uint64_t limit = 0, bytes = 0, total = 0;

  KirinoSource callbacks() {
    return {this,
            [](void *p) {
              auto &s = *static_cast<MeteredSource *>(p);
              return s.original.info(s.original.context);
            },
            [](void *p, uint8_t *data, size_t size) {
              auto &s = *static_cast<MeteredSource *>(p);
              if (s.limit && s.bytes >= s.limit)
                return KirinoReadResult{KIRINO_LIMIT, 0, 0};
              if (s.limit)
                size = static_cast<size_t>(std::min<uint64_t>(size, s.limit - s.bytes));
              auto result = s.original.read(s.original.context, data, size);
              if (result.count > size)
                return KirinoReadResult{KIRINO_INVALID_DATA, 0, 0};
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

struct KirinoAppleWorker {
  // This context outlives demux and forwards its retain to the original source.
  MeteredSource input;
  Owned<KirinoDemux, kirino_demux_destroy> demux{nullptr, kirino_demux_destroy};
  Owned<KirinoCatalog, kirino_catalog_release> catalog{nullptr, kirino_catalog_release};
  std::vector<DecoderSlot> decoders;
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

  KirinoTrackID public_id(int32_t pid) const {
    for (const auto &slot : decoders)
      if (slot.id == pid)
        return slot.public_id;
    return {};
  }

  uint64_t generation = 0;
  KirinoAudioSelectionCommand audio_command{}, video_command{};
  KirinoSelectionResult audio_result{}, video_result{};
  uint64_t audio_revision = 0, video_revision = 0;
  uint64_t audio_recovery_bytes = 8 * 1024 * 1024;
  uint32_t audio_recovery_milliseconds = 5000;

  struct CaptionStore {
    int32_t pid;
    KirinoTrackID identity;
    KirinoCaptionPlane plane;
    Owned<KirinoAppleCaptions, kirino_apple_captions_release> handle;
  };

  std::vector<CaptionStore> caption_stores;
  Owned<KirinoCaptionBudget, kirino_caption_budget_release> caption_budget{
      nullptr, kirino_caption_budget_release};
  std::shared_ptr<const KirinoClockEvidence> caption_clock;
  std::deque<int64_t> pending_caption_offsets;

  Packet pending_packet{nullptr, kirino_packet_release};
  size_t packet_decoder = 0;
  Owned<KDProcessor, kd_destroy> kd{nullptr, kd_destroy};
  KDConfig kd_limits{8, 128 * 1024 * 1024};
  bool kd_draining = false, kd_ended = false;
  bool kd_format_reset = false, pending_retried = false;
  std::deque<VideoInterval> intervals;
  CVPixelBufferRef pending_pixel = nullptr;
  KDFrame pending_video{};
  VideoInterval pending_interval{};
  KirinoStatus terminal = KIRINO_AGAIN;
  CMTime seek_target = kCMTimeInvalid;
  std::vector<int32_t> seek_pending_tracks;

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
    if (v.codec != KIRINO_CODEC_AAC && v.codec != KIRINO_CODEC_H264 &&
        v.codec != KIRINO_CODEC_MPEG2VIDEO)
      return;
    if (!packets.empty() && kirino_packet_view(packets.back().packet.get())->epoch != v.epoch) {
      packets.clear();
      packet_bytes = 0;
    }
    if (v.payload_size > replay_limit)
      return;
    while (!packets.empty() &&
           (packet_bytes + v.payload_size > replay_limit || packets.size() >= packet_limit)) {
      packet_bytes -= kirino_packet_view(packets.front().packet.get())->payload_size;
      packets.pop_front();
    }
    auto id = track_identity(*kirino_media_catalog_view(common.get()), v.service_id, v.track_id);
    if (!id.value)
      return;
    kirino_packet_retain(packet);
    packet_bytes += v.payload_size;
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
      retained += kirino_packet_view(p.get())->payload_size;
    for (auto it = begin; it != packets.end(); ++it) {
      const auto &p = *kirino_packet_view(it->packet.get());
      if (!same_identity(it->identity, slot.public_id) || p.epoch != decode_config.epoch)
        continue;
      if (retained + p.payload_size > replay_limit)
        return false;
      retained += p.payload_size;
      kirino_packet_retain(it->packet.get());
      replay_packets.emplace_back(it->packet.get(), kirino_packet_release);
    }
    return true;
  }

  void remove_kind(KirinoMediaKind kind) {
    auto is_kind = [&](int32_t pid) {
      for (const auto &slot : decoders)
        if (slot.id == pid && slot.kind == kind)
          return true;
      if (replacement)
        for (const auto &slot : replacement->decoders)
          if (slot.id == pid && slot.kind == kind)
            return true;
      return false;
    };
    if (pending_packet && is_kind(kirino_packet_view(pending_packet.get())->track_id))
      pending_packet.reset();
    std::erase_if(replay_packets,
                  [&](auto &p) { return is_kind(kirino_packet_view(p.get())->track_id); });
    if (replacement) {
      for (const auto &slot : decoders)
        if (slot.kind == kind)
          std::erase(replacement->preserved, slot.id);
      std::erase_if(replacement->decoders, [=](auto &s) { return s.kind == kind; });
    }
    std::erase_if(decoders, [=](auto &s) { return s.kind == kind; });
    if (pending_packet) {
      auto id = kirino_packet_view(pending_packet.get())->track_id;
      auto s = std::find_if(decoders.begin(), decoders.end(), [=](auto &s) { return s.id == id; });
      if (s == decoders.end())
        pending_packet.reset();
      else
        packet_decoder = size_t(s - decoders.begin());
    }
    if (kind == KIRINO_MEDIA_VIDEO) {
      if (pending_pixel)
        CVPixelBufferRelease(pending_pixel);
      pending_pixel = nullptr;
      kd.reset();
      intervals.clear();
      kd_draining = kd_ended = kd_format_reset = false;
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
          track.format != KIRINO_TRACK_FORMAT_TS ||
          track.ts.service_id != legacy.selected_service_id)
        continue;
      auto found = std::find_if(old.begin(), old.end(), [&](auto &entry) {
        return same_identity(entry.identity, track.id) && entry.plane == track.caption_plane;
      });
      if (found != old.end() &&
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
      config.has_caption_timing = track.has_caption_timing;
      config.caption_timing = track.caption_timing;
      config.budget = caption_budget.get();
      config.max_captions = 128;
      config.max_input_bytes = 256 * 1024;
      config.max_regions = 64;
      KirinoAppleCaptions *raw = nullptr;
      if (caption_budget && kirino_apple_captions_create(&config, &raw) == KIRINO_OK)
        caption_stores.push_back(
            {track.ts.pid, track.id, track.caption_plane, {raw, kirino_apple_captions_release}});
    }
  }

  void observe_captions(const KirinoPacket *packet) {
    if (packet->clock &&
        packet->clock->sid == kirino_catalog_view(catalog.get())->selected_service_id)
      caption_clock = packet->clock;
    const auto &v = *kirino_packet_view(packet);
    Owned<KirinoClockPublication, kirino_clock_publication_release> publication(
        nullptr, kirino_clock_publication_release);
    KirinoClockPublication *raw = nullptr;
    if (kirino_demux_clock_publication(demux.get(), &raw) == KIRINO_OK)
      publication.reset(raw);
    const auto &current = *kirino_media_catalog_view(common.get());
    auto make_clock = [&](int64_t offset) {
      KirinoCaptionFeedClock clock{};
      clock.observation = current.observation;
      clock.physical_offset = offset;
      clock.publication = publication.get();
      if (caption_clock && offset >= 0 && demux->analysis->clocks) {
        clock.detection_time =
            demux->analysis->clocks->observation_time(uint64_t(offset), *caption_clock);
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
      if (entry.pid == v.track_id) {
        auto clock = make_clock(v.physical_offset);
        kirino_apple_captions_feed_at(entry.handle.get(), packet, &clock);
        if (entry.plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE && !clock.detection_time.valid &&
            v.physical_offset >= 0) {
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
      reset_captions();
    }
    bool changed_identity = std::any_of(decoders.begin(), decoders.end(), [&](const auto &slot) {
      return !same_identity(slot.public_id, track_identity(*kirino_media_catalog_view(common.get()),
                                                           view.service_id, slot.id));
    });
    for (auto &entry : caption_stores)
      if (!same_identity(entry.identity, track_identity(*kirino_media_catalog_view(common.get()),
                                                        view.service_id, entry.pid)))
        changed_identity = true;
    if (!changed_identity && !kirino_demux_catalog_changed(demux.get(), catalog.get()))
      return KIRINO_OK;
    KirinoCatalog *raw = nullptr;
    auto status = kirino_demux_catalog(demux.get(), &raw);
    if (status != KIRINO_OK)
      return status;
    auto next = std::make_unique<PipelineReplacement>();
    next->catalog.reset(raw);
    const auto &catalog = *kirino_catalog_view(raw);
    status = make_decoders(catalog, *kirino_media_catalog_view(common.get()), decode_config,
                           audio_command, audio_revision + 1, next->audio_result, video_command,
                           video_revision + 1, next->video_result, decoders, next->decoders,
                           changed_epoch ? nullptr : &next->preserved);
    if (status != KIRINO_OK)
      return status;
    auto preserved = [&](const auto &slot) {
      return std::find(next->preserved.begin(), next->preserved.end(), slot.id) !=
             next->preserved.end();
    };
    next->video_changed =
        changed_epoch ||
        std::any_of(decoders.begin(), decoders.end(),
                    [&](const auto &slot) {
                      return slot.kind == KIRINO_MEDIA_VIDEO && !preserved(slot);
                    }) ||
        std::any_of(next->decoders.begin(), next->decoders.end(),
                    [](const auto &slot) { return slot.kind == KIRINO_MEDIA_VIDEO; });
    next->first = std::move(packet);
    replacement = std::move(next);
    if (!replacement->video_changed)
      install_replacement();
    return KIRINO_OK;
  }

  bool preserve_decoder(const DecoderSlot &slot) const {
    return replacement && std::find(replacement->preserved.begin(), replacement->preserved.end(),
                                    slot.id) != replacement->preserved.end();
  }

  void install_replacement() {
    for (auto &slot : decoders)
      if (preserve_decoder(slot))
        replacement->decoders.push_back(std::move(slot));
    const bool video_changed = replacement->video_changed;
    bool audio_preserved = std::any_of(decoders.begin(), decoders.end(), [&](const auto &slot) {
      return slot.kind == KIRINO_MEDIA_AUDIO && preserve_decoder(slot);
    });
    const auto next_audio = replacement->audio_result;
    if (!audio_preserved && (audio_result.state != next_audio.state ||
                             !same_identity(audio_result.applied_track, next_audio.applied_track) ||
                             next_audio.state == KIRINO_SELECTION_AVAILABLE))
      ++audio_revision;
    audio_result = next_audio;
    audio_result.media_revision = audio_revision;
    const auto next_video = replacement->video_result;
    if (video_changed && (video_result.state != next_video.state ||
                          !same_identity(video_result.applied_track, next_video.applied_track) ||
                          next_video.state == KIRINO_SELECTION_AVAILABLE))
      ++video_revision;
    video_result = next_video;
    video_result.media_revision = video_revision;
    catalog = std::move(replacement->catalog);
    decoders = std::move(replacement->decoders);
    pending_packet = std::move(replacement->first);
    replacement.reset();
    decode_config.epoch = kirino_catalog_view(catalog.get())->epoch;
    if (video_changed) {
      if (kd)
        kd_reset(kd.get(), decode_config.epoch);
      kd_draining = kd_ended = kd_format_reset = false;
      intervals.clear();
    }
    const auto &view = *kirino_catalog_view(catalog.get());
    reset_captions();
    if (pending_packet)
      observe_captions(pending_packet.get());
    auto slot = std::find_if(decoders.begin(), decoders.end(), [&](const auto &s) {
      return s.id == kirino_packet_view(pending_packet.get())->track_id;
    });
    if (slot == decoders.end())
      pending_packet.reset();
    else
      packet_decoder = static_cast<size_t>(slot - decoders.begin());
    if (CMTIME_IS_NUMERIC(seek_target)) {
      seek_pending_tracks.clear();
      for (const auto &s : decoders)
        seek_pending_tracks.push_back(s.id);
    }
  }

  ~KirinoAppleWorker() {
    if (pending_pixel)
      CVPixelBufferRelease(pending_pixel);
  }

  KirinoStatus video_sample(CVPixelBufferRef pixel, CMTime pts, CMTime duration, uint64_t epoch,
                            int32_t track, uint64_t format, KirinoTrackID identity,
                            uint64_t revision,
                            const std::shared_ptr<const KirinoClockEvidence> &clock,
                            KirinoAppleMedia **out) {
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
    }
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
    CMVideoFormatDescriptionRef description = nullptr;
    if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixel, &description) !=
        noErr)
      return KIRINO_UNSUPPORTED;
    CMSampleTimingInfo timing{duration, pts, kCMTimeInvalid};
    auto status = CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pixel, description,
                                                           &timing, &media->sample);
    CFRelease(description);
    if (status != noErr)
      return KIRINO_IO_ERROR;
    media->view = {KIRINO_MEDIA_VIDEO,
                   identity,
                   track,
                   epoch,
                   format,
                   0,
                   revision,
                   CVPixelBufferGetDataSize(pixel)};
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
      if (status == KD_END)
        kd_ended = true;
      return kd_status(status);
    }
    const auto &frame = *kd_output_view(raw);
    if (intervals.empty() || CMTimeCompare(frame.pts, intervals.front().start) < 0 ||
        CMTimeCompare(frame.pts, intervals.front().end) >= 0)
      return KIRINO_IO_ERROR;
    auto interval = intervals.front();
    auto result =
        video_sample(frame.buffer, frame.pts, frame.duration, frame.epoch, interval.track,
                     interval.format, interval.identity, interval.revision, interval.clock, out);
    if (CMTimeCompare(CMTimeAdd(frame.pts, frame.duration), interval.end) == 0)
      intervals.pop_front();
    return result;
  }

  KirinoStatus convert(KirinoFrame *frame, int32_t track, KirinoAppleMedia **out) {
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
      auto media = std::make_unique<KirinoAppleMedia>();
      auto status = kirino_apple_copy_audio_sample(frame, &media->sample);
      if (status != KIRINO_OK)
        return status;
      media->view = {view.kind,
                     public_id(track),
                     track,
                     view.epoch,
                     view.format_id,
                     slot->media_revision,
                     0,
                     CMSampleBufferGetTotalSampleSize(media->sample)};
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
    auto status = kirino_apple_copy_pixel_buffer(frame, &pending_pixel);
    if (status != KIRINO_OK)
      return status;
    auto pts = CMTimeMake(view.pts.value, view.pts.timescale);
    auto duration = CMTimeMake(view.duration.value, view.duration.timescale);
    if (view.field_order == KIRINO_FIELD_PROGRESSIVE && !kd) {
      auto result = video_sample(pending_pixel, pts, duration, view.epoch, track, view.format_id,
                                 slot->public_id, slot->media_revision, frame->clock, out);
      CVPixelBufferRelease(pending_pixel);
      pending_pixel = nullptr;
      return result;
    }
    if (!kd) {
      KDProcessor *raw = nullptr;
      auto status = kd_create(&kd_limits, &raw);
      if (status != KD_OK)
        return kd_status(status);
      kd.reset(raw);
    }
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
                        frame->clock};
    return KIRINO_AGAIN;
  }

  KirinoStatus next_unfiltered(KirinoAppleMedia **out) {
    for (auto kind : {KIRINO_MEDIA_AUDIO, KIRINO_MEDIA_VIDEO}) {
      auto aligning = std::find_if(decoders.begin(), decoders.end(), [=](auto &s) {
        return s.kind == kind && CMTIME_IS_NUMERIC(s.minimum_time);
      });
      if (aligning != decoders.end() &&
          (input.total - aligning->alignment_offset + aligning->replay_bytes >=
               audio_recovery_bytes ||
           std::chrono::steady_clock::now() - aligning->alignment_started >=
               std::chrono::milliseconds(audio_recovery_milliseconds))) {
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
    for (unsigned work = 0; work < 4096; ++work) {
      if (kd && !kd_ended) {
        auto status = receive_kd(out);
        if (status == KIRINO_OK)
          return status;
        if (status != KIRINO_AGAIN && status != KIRINO_END)
          return status;
      }
      if (pending_pixel) {
        if (kd_format_reset) {
          if (!kd_draining) {
            auto status = kd_drain(kd.get());
            if (status != KD_OK && status != KD_END && status != KD_AGAIN)
              return kd_status(status);
            if (status != KD_AGAIN)
              kd_draining = true;
          }
          if (!kd_ended)
            continue;
          kd_reset(kd.get(), pending_video.epoch);
          intervals.clear();
          kd_format_reset = kd_draining = kd_ended = false;
        }
        auto status = kd_send(kd.get(), &pending_video);
        if (status == KD_UNSUPPORTED && !pending_retried) {
          pending_retried = kd_format_reset = true;
          continue;
        }
        if (status != KD_OK) {
          if (status != KD_AGAIN) {
            CVPixelBufferRelease(pending_pixel);
            pending_pixel = nullptr;
          }
          return kd_status(status);
        }
        intervals.push_back(pending_interval);
        CVPixelBufferRelease(pending_pixel);
        pending_pixel = nullptr;
        continue;
      }
      bool all_ended = true;
      for (auto &slot : decoders) {
        if (slot.ended || preserve_decoder(slot))
          continue;
        KirinoFrame *raw = nullptr;
        auto status = kirino_decoder_receive(slot.decoder.get(), &raw);
        Frame frame(raw, kirino_frame_release);
        if (status == KIRINO_END) {
          slot.ended = true;
          continue;
        }
        all_ended = false;
        if (status == KIRINO_OK) {
          auto result = convert(raw, slot.id, out);
          if (result != KIRINO_AGAIN)
            return result;
          break;
        }
        if (status != KIRINO_AGAIN)
          return status;
      }
      if (pending_pixel)
        continue;
      if (pending_packet) {
        auto &slot = decoders[packet_decoder];
        const auto &packet = *kirino_packet_view(pending_packet.get());
        if (!slot.has_start) {
          if (packet.physical_offset < slot.minimum_offset) {
            pending_packet.reset();
            continue;
          }
          if (slot.needs_random_access && !packet.random_access) {
            pending_packet.reset();
            continue;
          }
          slot.needs_random_access = false;
          slot.has_start = true;
        }
        auto status =
            kirino_decoder_send(decoders[packet_decoder].decoder.get(), pending_packet.get());
        if (status == KIRINO_AGAIN)
          return status;
        pending_packet.reset();
        if (status != KIRINO_OK)
          return status;
        continue;
      }
      if (!replay_packets.empty()) {
        auto replay = std::move(replay_packets.front());
        replay_packets.pop_front();
        const auto &view = *kirino_packet_view(replay.get());
        auto slot = std::find_if(decoders.begin(), decoders.end(),
                                 [&](auto &s) { return s.id == view.track_id; });
        if (slot != decoders.end()) {
          slot->replay_bytes += view.payload_size;
          packet_decoder = size_t(slot - decoders.begin());
          pending_packet = std::move(replay);
        }
        continue;
      }
      if (terminal == KIRINO_AGAIN && !replacement) {
        KirinoPacket *raw = nullptr;
        auto status = kirino_demux_next(demux.get(), &raw);
        Packet packet(raw, kirino_packet_release);
        if (status == KIRINO_OK) {
          kirino_packet_retain(raw);
          Packet observed(raw, kirino_packet_release);
          auto updated = update_pipeline(packet);
          if (updated != KIRINO_OK)
            return updated;
          remember(observed.get());
          if (replacement || !packet)
            continue;
          const auto &view = *kirino_packet_view(raw);
          observe_captions(raw);
          for (size_t i = 0; i < decoders.size(); ++i)
            if (decoders[i].id == view.track_id) {
              packet_decoder = i;
              pending_packet = std::move(packet);
              break;
            }
          continue;
        }
        if (status != KIRINO_END && status != KIRINO_IO_ERROR)
          return status;
        terminal = status;
      }
      for (auto &slot : decoders)
        if (!slot.drain_sent && !preserve_decoder(slot)) {
          auto status = kirino_decoder_drain(slot.decoder.get());
          if (status == KIRINO_OK || status == KIRINO_END)
            slot.drain_sent = true;
          else if (status != KIRINO_AGAIN)
            return status;
        }
      if (!all_ended)
        continue;
      if (kd && !kd_draining && (!replacement || replacement->video_changed)) {
        auto status = kd_drain(kd.get());
        if (status == KD_OK || status == KD_END)
          kd_draining = true;
        else if (status != KD_AGAIN)
          return kd_status(status);
        continue;
      }
      if (replacement && (!replacement->video_changed || !kd || kd_ended)) {
        install_replacement();
        continue;
      }
      if (!kd || kd_ended) {
        for (auto kind : {KIRINO_MEDIA_AUDIO, KIRINO_MEDIA_VIDEO}) {
          bool unaligned = std::any_of(decoders.begin(), decoders.end(), [=](auto &s) {
            return s.kind == kind && CMTIME_IS_NUMERIC(s.minimum_time);
          });
          if (unaligned) {
            remove_kind(kind);
            auto &result = kind == KIRINO_MEDIA_AUDIO ? audio_result : video_result;
            auto &revision = kind == KIRINO_MEDIA_AUDIO ? audio_revision : video_revision;
            result.applied_track = {};
            result.state = KIRINO_SELECTION_UNAVAILABLE;
            result.reason = KIRINO_SELECTION_ALIGNMENT_LIMIT;
            result.media_revision = ++revision;
          }
        }
        return terminal;
      }
    }
    return KIRINO_AGAIN;
  }

  KirinoStatus next(KirinoAppleMedia **out) {
    for (unsigned work = 0; work < 4096; ++work) {
      auto status = next_unfiltered(out);
      if (status != KIRINO_OK || !CMTIME_IS_NUMERIC(seek_target))
        return status;
      auto pending =
          std::find(seek_pending_tracks.begin(), seek_pending_tracks.end(), (*out)->view.ts_pid);
      if (pending == seek_pending_tracks.end())
        return KIRINO_OK;
      const auto end = CMTimeAdd(CMSampleBufferGetPresentationTimeStamp((*out)->sample),
                                 CMSampleBufferGetDuration((*out)->sample));
      if (CMTimeCompare(end, seek_target) <= 0) {
        delete *out;
        *out = nullptr;
        continue;
      }
      seek_pending_tracks.erase(pending);
      if (seek_pending_tracks.empty())
        seek_target = kCMTimeInvalid;
      input.limit = 0;
      return KIRINO_OK;
    }
    return KIRINO_AGAIN;
  }
};

extern "C" KirinoStatus kirino_apple_worker_open(const KirinoSource *source,
                                                 const KirinoAppleWorkerConfig *requested,
                                                 KirinoAppleWorker **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!source || !source->info || !source->read || !source->seek || !source->cancel ||
      !source->retain || !source->release)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto started = std::chrono::steady_clock::now();
    const auto config = requested ? *requested : KirinoAppleWorkerConfig{};
    auto worker = std::make_unique<KirinoAppleWorker>();
    worker->generation = config.worker_generation;
    if (config.caption_budget) {
      kirino_caption_budget_retain(config.caption_budget);
      worker->caption_budget.reset(config.caption_budget);
    }
    worker->audio_recovery_bytes =
        config.demux.max_recovery_bytes ? config.demux.max_recovery_bytes : 8 * 1024 * 1024;
    worker->audio_recovery_milliseconds =
        config.demux.max_recovery_milliseconds ? config.demux.max_recovery_milliseconds : 5000;
    worker->input.original = *source;
    auto metered = worker->input.callbacks();
    if (config.max_kd_frames)
      worker->kd_limits.max_pending_frames = config.max_kd_frames;
    if (config.max_kd_bytes)
      worker->kd_limits.max_pending_bytes = config.max_kd_bytes;
    KirinoDemux *demux = nullptr;
    auto status =
        kirino_demux_open_with_input_info(&metered, &config.demux, &demux, config.input_result);
    if (status != KIRINO_OK)
      return status;
    worker->demux.reset(demux);
    if (config.time_probe_source) {
      auto probe = config.time_probe;
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
      const auto budget = std::min(probe.max_milliseconds ? probe.max_milliseconds : 1000u, 1000u);
      if (elapsed < budget) {
        probe.max_milliseconds = budget - uint32_t(elapsed);
        const auto result = kirino_demux_probe_time_info(demux, config.time_probe_source, &probe);
        if (result == KIRINO_SOURCE_CHANGED || result == KIRINO_CANCELLED)
          return result;
      }
    }
    if (config.seek_enabled) {
      if (!config.seek.valid || config.seek.timescale <= 0 || config.seek.value < 0)
        return KIRINO_INVALID_DATA;
      worker->seek_target = CMTimeMake(config.seek.value, config.seek.timescale);
      auto preroll =
          CMTimeSubtract(worker->seek_target, CMTimeMake(config.seek_preroll_milliseconds, 1000));
      if (CMTimeCompare(preroll, kCMTimeZero) < 0)
        preroll = kCMTimeZero;
      auto target = KirinoTime{preroll.value, preroll.timescale, 0, true};
      worker->input.limit =
          config.demux.max_recovery_bytes ? config.demux.max_recovery_bytes : 8 * 1024 * 1024;
      worker->input.bytes = 0;
      KirinoTime actual{};
      status = kirino_demux_seek(demux, target, &actual);
      if (status != KIRINO_OK)
        return status;
    }
    KirinoCatalog *catalog = nullptr;
    status = kirino_demux_catalog(demux, &catalog);
    if (status != KIRINO_OK)
      return status;
    worker->catalog.reset(catalog);
    auto view = kirino_catalog_view(catalog);
    auto decode_config = config.decode;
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
    worker->reset_captions();
    if (config.seek_enabled)
      for (const auto &slot : worker->decoders)
        worker->seek_pending_tracks.push_back(slot.id);
    *out = worker.release();
    return KIRINO_OK;
  });
}

extern "C" KirinoMediaCatalog *kirino_apple_worker_media_catalog(const KirinoAppleWorker *worker) {
  if (!worker)
    return nullptr;
  kirino_media_catalog_retain(worker->common.get());
  return worker->common.get();
}

extern "C" KirinoStatus kirino_apple_worker_next(KirinoAppleWorker *worker,
                                                 KirinoAppleMedia **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!worker)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto status = worker->next(out);
    auto metadata = worker->refresh_common();
    return metadata == KIRINO_OK ? status : metadata;
  });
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

extern "C" uint64_t kirino_apple_worker_media_catalog_revision(const KirinoAppleWorker *worker) {
  return worker && worker->common ? kirino_media_catalog_view(worker->common.get())->revision : 0;
}

static KirinoStatus select_track(KirinoAppleWorker *worker,
                                 const KirinoAudioSelectionCommand *command,
                                 KirinoSelectionResult *out, KirinoMediaKind kind) {
  if (!worker || !command || !out || command->mode < KIRINO_SELECT_AUTOMATIC ||
      command->mode > KIRINO_SELECT_UNAVAILABLE ||
      (command->dual_mono != KIRINO_AAC_DEFAULT && command->dual_mono != KIRINO_AAC_MAIN &&
       command->dual_mono != KIRINO_AAC_SUB))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto &common = *kirino_media_catalog_view(worker->common.get());
    if (command->source.value != common.source.value)
      return KIRINO_INVALID_DATA;
    const auto &catalog = *kirino_catalog_view(
        worker->replacement ? worker->replacement->catalog.get() : worker->catalog.get());
    auto &revision = kind == KIRINO_MEDIA_AUDIO ? worker->audio_revision : worker->video_revision;
    auto &intent = kind == KIRINO_MEDIA_AUDIO ? worker->audio_command : worker->video_command;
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
                     (kind != KIRINO_MEDIA_AUDIO || intent.dual_mono == command->dual_mono);
    DecoderSlot next;
    auto config = worker->decode_config;
    config.epoch = catalog.epoch;
    config.aac_selection = command->dual_mono;
    if (track && !unchanged) {
      auto status = create_slot(*track, common, config, revision + 1, next);
      if (status != KIRINO_OK) {
        result.state = KIRINO_SELECTION_UNAVAILABLE;
        result.reason = KIRINO_SELECTION_UNSUPPORTED;
        result.applied_track = {};
        track = nullptr;
      }
      if (track && command->position.valid && command->position.timescale > 0)
        next.minimum_time = CMTimeMake(command->position.value, command->position.timescale);
    }
    if (!unchanged) {
      ++revision;
      worker->remove_kind(kind);
      if (track) {
        next.alignment_offset = worker->input.total;
        next.alignment_started = std::chrono::steady_clock::now();
        next.needs_random_access = kind == KIRINO_MEDIA_VIDEO;
        auto replayed = worker->replay_for(next, command->position);
        if (!replayed) {
          result.state = KIRINO_SELECTION_UNAVAILABLE;
          result.reason = KIRINO_SELECTION_ALIGNMENT_LIMIT;
          result.applied_track = {};
          track = nullptr;
        }
        if (track)
          slots.push_back(std::move(next));
      }
    }
    intent = *command;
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
  if (worker)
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
  std::unique_ptr<kirino::analysis::Reservation> reservation;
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
    auto p = std::make_unique<KirinoOwnedClockProof>();
    p->clock = m->clock;
    auto pts = CMSampleBufferGetPresentationTimeStamp(m->sample),
         dur = CMSampleBufferGetDuration(m->sample);
    p->native = m->view.epoch;
    p->track = m->view.track_id;
    p->pts = {pts.value, pts.timescale, p->native, CMTIME_IS_NUMERIC(pts) != 0};
    p->duration = {dur.value, dur.timescale, p->native, CMTIME_IS_NUMERIC(dur) != 0};
    p->reservation = std::make_unique<kirino::analysis::Reservation>(
        m->clock->reservation->budget, kirino::analysis::Usage{0, 0, sizeof(*p) + 64, 0});
    *out = p.release();
    return KIRINO_OK;
  });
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

extern "C" KirinoStatus kirino_apple_worker_clock_publication(KirinoAppleWorker *w,
                                                              KirinoClockPublication **out) {
  return kirino_demux_clock_publication(w ? w->demux.get() : nullptr, out);
}
