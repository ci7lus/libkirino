// SPDX-License-Identifier: MPL-2.0
#include "KirinoMediaWorker.h"
#include "api/status_boundary.hpp"
#include "kirino_deinterlace.h"
#include <algorithm>
#include <deque>
#include <memory>
#include <vector>

template <class T, auto Release> using Owned = std::unique_ptr<T, decltype(Release)>;
using Packet = Owned<KirinoPacket, kirino_packet_release>;
using Frame = Owned<KirinoFrame, kirino_frame_release>;

struct KirinoAppleMedia {
  KirinoAppleMediaView view{};
  CMSampleBufferRef sample = nullptr;

  ~KirinoAppleMedia() {
    if (sample)
      CFRelease(sample);
  }
};

struct DecoderSlot {
  Owned<KirinoDecoder, kirino_decoder_destroy> decoder{nullptr, kirino_decoder_destroy};
  int32_t id;
  KirinoMediaKind kind;
  bool drain_sent = false, ended = false;
};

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
};

struct MeteredSource {
  KirinoSource original{};
  uint64_t limit = 0, bytes = 0;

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
  Owned<KirinoAppleCaptions, kirino_apple_captions_release> captions{nullptr,
                                                                     kirino_apple_captions_release};
  int32_t caption_track = -1;
  Packet pending_packet{nullptr, kirino_packet_release};
  size_t packet_decoder = 0;
  Owned<KDProcessor, kd_destroy> kd{nullptr, kd_destroy};
  KDConfig kd_limits{8, 128 * 1024 * 1024};
  bool kd_draining = false, kd_ended = false;
  std::deque<VideoInterval> intervals;
  CVPixelBufferRef pending_pixel = nullptr;
  KDFrame pending_video{};
  VideoInterval pending_interval{};
  KirinoStatus terminal = KIRINO_AGAIN;
  CMTime seek_target = kCMTimeInvalid;
  std::vector<int32_t> seek_pending_tracks;

  ~KirinoAppleWorker() {
    if (pending_pixel)
      CVPixelBufferRelease(pending_pixel);
  }

  KirinoStatus video_sample(CVPixelBufferRef pixel, CMTime pts, CMTime duration, uint64_t epoch,
                            int32_t track, uint64_t format, KirinoAppleMedia **out) {
    if (!CMTIME_IS_NUMERIC(pts) || !CMTIME_IS_NUMERIC(duration) ||
        CMTimeCompare(duration, kCMTimeZero) <= 0)
      return KIRINO_INVALID_DATA;
    auto media = std::make_unique<KirinoAppleMedia>();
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
    media->view = {KIRINO_MEDIA_VIDEO, track, epoch, format, CVPixelBufferGetDataSize(pixel)};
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
    auto result = video_sample(frame.buffer, frame.pts, frame.duration, frame.epoch, interval.track,
                               interval.format, out);
    if (CMTimeCompare(CMTimeAdd(frame.pts, frame.duration), interval.end) == 0)
      intervals.pop_front();
    return result;
  }

  KirinoStatus convert(KirinoFrame *frame, int32_t track, KirinoAppleMedia **out) {
    const auto &view = *kirino_frame_view(frame);
    if (view.kind == KIRINO_MEDIA_AUDIO) {
      auto media = std::make_unique<KirinoAppleMedia>();
      auto status = kirino_apple_copy_audio_sample(frame, &media->sample);
      if (status != KIRINO_OK)
        return status;
      media->view = {view.kind, track, view.epoch, view.format_id,
                     CMSampleBufferGetTotalSampleSize(media->sample)};
      *out = media.release();
      return KIRINO_OK;
    }
    if (!view.pts.valid || !view.duration.valid)
      return KIRINO_INVALID_DATA;
    auto status = kirino_apple_copy_pixel_buffer(frame, &pending_pixel);
    if (status != KIRINO_OK)
      return status;
    auto pts = CMTimeMake(view.pts.value, view.pts.timescale);
    auto duration = CMTimeMake(view.duration.value, view.duration.timescale);
    if (view.field_order == KIRINO_FIELD_PROGRESSIVE && !kd) {
      auto result =
          video_sample(pending_pixel, pts, duration, view.epoch, track, view.format_id, out);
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
    pending_interval = {pts, CMTimeAdd(pts, duration), track, view.format_id};
    return KIRINO_AGAIN;
  }

  KirinoStatus next_unfiltered(KirinoAppleMedia **out) {
    for (unsigned work = 0; work < 4096; ++work) {
      if (kd && !kd_ended) {
        auto status = receive_kd(out);
        if (status == KIRINO_OK)
          return status;
        if (status != KIRINO_AGAIN && status != KIRINO_END)
          return status;
      }
      if (pending_pixel) {
        auto status = kd_send(kd.get(), &pending_video);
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
        if (slot.ended)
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
        auto status =
            kirino_decoder_send(decoders[packet_decoder].decoder.get(), pending_packet.get());
        if (status == KIRINO_AGAIN)
          return status;
        pending_packet.reset();
        if (status != KIRINO_OK)
          return status;
        continue;
      }
      if (terminal == KIRINO_AGAIN) {
        KirinoPacket *raw = nullptr;
        auto status = kirino_demux_next(demux.get(), &raw);
        Packet packet(raw, kirino_packet_release);
        if (status == KIRINO_OK) {
          const auto &view = *kirino_packet_view(raw);
          if (view.track_id == caption_track && captions)
            kirino_apple_captions_feed(captions.get(), raw);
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
        if (!slot.drain_sent) {
          auto status = kirino_decoder_drain(slot.decoder.get());
          if (status == KIRINO_OK || status == KIRINO_END)
            slot.drain_sent = true;
          else if (status != KIRINO_AGAIN)
            return status;
        }
      if (!all_ended)
        continue;
      if (kd && !kd_draining) {
        auto status = kd_drain(kd.get());
        if (status == KD_OK || status == KD_END)
          kd_draining = true;
        else if (status != KD_AGAIN)
          return kd_status(status);
        continue;
      }
      if (!kd || kd_ended)
        return terminal;
    }
    return KIRINO_AGAIN;
  }

  KirinoStatus next(KirinoAppleMedia **out) {
    for (unsigned work = 0; work < 4096; ++work) {
      auto status = next_unfiltered(out);
      if (status != KIRINO_OK || !CMTIME_IS_NUMERIC(seek_target))
        return status;
      auto pending =
          std::find(seek_pending_tracks.begin(), seek_pending_tracks.end(), (*out)->view.track_id);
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
    const auto config = requested ? *requested : KirinoAppleWorkerConfig{};
    auto worker = std::make_unique<KirinoAppleWorker>();
    worker->input.original = *source;
    auto metered = worker->input.callbacks();
    if (config.max_kd_frames)
      worker->kd_limits.max_pending_frames = config.max_kd_frames;
    if (config.max_kd_bytes)
      worker->kd_limits.max_pending_bytes = config.max_kd_bytes;
    KirinoDemux *demux = nullptr;
    auto status = kirino_demux_open(&metered, &config.demux, &demux);
    if (status != KIRINO_OK)
      return status;
    worker->demux.reset(demux);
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
    bool video = false, audio = false;
    for (size_t i = 0; i < view->track_count; ++i) {
      const auto &track = view->tracks[i];
      if (track.service_id != view->selected_service_id)
        continue;
      if (track.kind == KIRINO_MEDIA_CAPTION && !worker->captions) {
        KirinoAppleCaptions *captions = nullptr;
        if (kirino_apple_captions_create(view->epoch, &captions) == KIRINO_OK) {
          worker->captions.reset(captions);
          worker->caption_track = track.track_id;
        }
      }
      bool *selected = track.kind == KIRINO_MEDIA_VIDEO   ? &video
                       : track.kind == KIRINO_MEDIA_AUDIO ? &audio
                                                          : nullptr;
      if (!selected || *selected)
        continue;
      KirinoDecoder *decoder = nullptr;
      status = kirino_decoder_create(&track, &decode_config, &decoder);
      if (status != KIRINO_OK)
        return status;
      DecoderSlot slot;
      slot.id = track.track_id;
      slot.kind = track.kind;
      if (config.seek_enabled)
        worker->seek_pending_tracks.push_back(track.track_id);
      slot.decoder.reset(decoder);
      worker->decoders.push_back(std::move(slot));
      *selected = true;
    }
    if (worker->decoders.empty())
      return KIRINO_UNSUPPORTED;
    *out = worker.release();
    return KIRINO_OK;
  });
}

extern "C" KirinoCatalog *kirino_apple_worker_catalog(const KirinoAppleWorker *worker) {
  if (!worker)
    return nullptr;
  kirino_catalog_retain(worker->catalog.get());
  return worker->catalog.get();
}

extern "C" KirinoStatus kirino_apple_worker_next(KirinoAppleWorker *worker,
                                                 KirinoAppleMedia **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!worker)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] { return worker->next(out); });
}

extern "C" void kirino_apple_worker_destroy(KirinoAppleWorker *worker) { delete worker; }

extern "C" KirinoAppleCaptions *kirino_apple_worker_captions(const KirinoAppleWorker *worker) {
  auto captions = worker ? worker->captions.get() : nullptr;
  kirino_apple_captions_retain(captions);
  return captions;
}

extern "C" KirinoStatus kirino_apple_worker_select_audio(KirinoAppleWorker *worker, int32_t id,
                                                         KirinoAACSelection mode) {
  if (!worker || (mode != KIRINO_AAC_DEFAULT && mode != KIRINO_AAC_MAIN && mode != KIRINO_AAC_SUB))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto &catalog = *kirino_catalog_view(worker->catalog.get());
    const KirinoTrackView *track = nullptr;
    for (size_t i = 0; i < catalog.track_count; ++i)
      if (catalog.tracks[i].track_id == id &&
          catalog.tracks[i].service_id == catalog.selected_service_id &&
          catalog.tracks[i].kind == KIRINO_MEDIA_AUDIO)
        track = &catalog.tracks[i];
    auto slot = std::find_if(worker->decoders.begin(), worker->decoders.end(),
                             [](const auto &s) { return s.kind == KIRINO_MEDIA_AUDIO; });
    if (!track || slot == worker->decoders.end())
      return KIRINO_INVALID_DATA;
    auto config = worker->decode_config;
    config.aac_selection = mode;
    KirinoDecoder *decoder = nullptr;
    auto status = kirino_decoder_create(track, &config, &decoder);
    if (status != KIRINO_OK)
      return status;
    if (worker->pending_packet &&
        kirino_packet_view(worker->pending_packet.get())->track_id == slot->id)
      worker->pending_packet.reset();
    for (auto &pending : worker->seek_pending_tracks)
      if (pending == slot->id)
        pending = id;
    slot->decoder.reset(decoder);
    slot->id = id;
    slot->drain_sent = slot->ended = false;
    return KIRINO_OK;
  });
}

extern "C" const KirinoAppleMediaView *kirino_apple_media_view(const KirinoAppleMedia *media) {
  return media ? &media->view : nullptr;
}

extern "C" CMSampleBufferRef kirino_apple_media_sample(const KirinoAppleMedia *media) {
  return media ? media->sample : nullptr;
}

extern "C" void kirino_apple_media_release(KirinoAppleMedia *media) { delete media; }
