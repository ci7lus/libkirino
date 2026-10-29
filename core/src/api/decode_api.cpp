// SPDX-License-Identifier: MPL-2.0
#include "decode/decoder_internal.hpp"
#include "timing/clock_map.hpp"

extern "C" KirinoClockStamp kirino_frame_clock_stamp(const KirinoFrame *f) {
  return f ? kirino::timing::evidence_stamp(f->clock) : KirinoClockStamp{};
}

#include <memory>
using kirino::api::boundary;
extern "C" {
KirinoStatus kirino_decoder_create(const KirinoTrackView *track,
                                   const KirinoDecodeConfig *requested, KirinoDecoder **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!track || track->time_base_num <= 0 || track->time_base_den <= 0 ||
      (!track->codec_config && track->codec_config_size))
    return KIRINO_INVALID_DATA;
  if (!track->id.source.value || !track->id.value || !track->service.value ||
      !track->observation.acquisition_epoch ||
      track->id.source.value != track->service.source.value ||
      track->id.source.value != track->observation.source.value)
    return KIRINO_INVALID_DATA;
  if (!track->configuration_revision)
    return KIRINO_AGAIN;
  if (track->codec_config_size > 1024 * 1024)
    return KIRINO_LIMIT;
  if (!((track->kind == KIRINO_MEDIA_AUDIO && track->codec == KIRINO_CODEC_AAC) ||
        (track->kind == KIRINO_MEDIA_VIDEO &&
         (track->codec == KIRINO_CODEC_H264 || track->codec == KIRINO_CODEC_MPEG2VIDEO))))
    return KIRINO_UNSUPPORTED;
  auto config = requested ? *requested : KirinoDecodeConfig{};
  if (config.video_path < KIRINO_DECODE_SOFTWARE ||
      config.video_path > KIRINO_DECODE_REQUIRE_HARDWARE ||
      config.aac_selection < KIRINO_AAC_DEFAULT || config.aac_selection > KIRINO_AAC_SUB)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto decoder = std::make_unique<KirinoDecoder>(*track, config);
    auto status = decoder->initialize();
    if (status == KIRINO_OK)
      *out = decoder.release();
    return status;
  });
}

KirinoStatus kirino_decoder_send(KirinoDecoder *d, const KirinoPacket *p) {
  if (!d)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return d->send(p); });
}

KirinoStatus kirino_decoder_receive(KirinoDecoder *d, KirinoFrame **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return d->receive(out); });
}

KirinoStatus kirino_decoder_drain(KirinoDecoder *d) {
  if (!d)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return d->drain(); });
}

void kirino_decoder_reset(KirinoDecoder *d, uint64_t epoch) {
  if (d)
    d->reset(epoch);
}

void kirino_decoder_destroy(KirinoDecoder *d) { delete d; }

const KirinoFrameView *kirino_frame_view(const KirinoFrame *f) { return f ? &f->view : nullptr; }

void kirino_frame_retain(KirinoFrame *f) {
  if (f)
    ++f->references;
}

void kirino_frame_release(KirinoFrame *f) {
  if (f && --f->references == 0)
    delete f;
}
}
