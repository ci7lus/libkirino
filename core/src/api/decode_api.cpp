// SPDX-License-Identifier: MPL-2.0
#include "catalog/codec_metadata.hpp"
#include "decode/decoder_internal.hpp"
#include "timing/clock_map.hpp"
#include <memory>
using kirino::api::boundary;
extern "C" {
KirinoClockStamp kirino_frame_clock_stamp(const KirinoFrame *f) {
  return f ? kirino::timing::evidence_stamp(f->clock) : KirinoClockStamp{};
}

KirinoStatus kirino_decoder_create(const KirinoTrackView *track,
                                   const KirinoDecodeConfig *requested, KirinoDecoder **out,
                                   KirinoDecodeFailure *failure) {
  if (failure)
    *failure = {};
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
  if (!((track->kind == KIRINO_MEDIA_AUDIO &&
         (track->codec == KIRINO_CODEC_AAC || track->codec == KIRINO_CODEC_AAC_LATM)) ||
        (track->kind == KIRINO_MEDIA_VIDEO &&
         (track->codec == KIRINO_CODEC_H264 || track->codec == KIRINO_CODEC_HEVC ||
          track->codec == KIRINO_CODEC_MPEG2VIDEO))))
    return KIRINO_UNSUPPORTED;
  auto config = requested ? *requested : KirinoDecodeConfig{};
  const auto image_limit = config.video_budget ? config.video_budget->state->limits.max_image_bytes
                                               : kirino_video_default_limits().max_image_bytes;
  if (config.max_packet_bytes > INT_MAX ||
      (track->kind == KIRINO_MEDIA_VIDEO && config.max_frame_bytes > image_limit))
    return KIRINO_LIMIT;
  if (config.video_path < KIRINO_DECODE_SOFTWARE ||
      config.video_path > KIRINO_DECODE_REQUIRE_HARDWARE ||
      config.aac_selection < KIRINO_AAC_DEFAULT || config.aac_selection > KIRINO_AAC_SUB)
    return KIRINO_INVALID_DATA;
  auto result = boundary([&] {
    auto decoder = std::make_unique<KirinoDecoder>(*track, config);
    auto status = decoder->initialize();
    if (status != KIRINO_OK)
      decoder->failure.input_consumed = false;
    if (failure)
      *failure = decoder->failure;
    if (status == KIRINO_OK)
      *out = decoder.release();
    return status;
  });
  if (result == KIRINO_NO_MEMORY && failure && failure->reason == KIRINO_DECODE_REASON_NONE)
    *failure = {KIRINO_DECODE_ALLOCATION_FAILED, AVERROR(ENOMEM), false};
  return result;
}

KirinoDecodeFailure kirino_decoder_failure(const KirinoDecoder *d) {
  return d ? d->failure : KirinoDecodeFailure{};
}

KirinoStatus kirino_decoder_format(const KirinoDecoder *d, KirinoDecodedTrackFormat *out) {
  if (out)
    *out = {};
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  if (!d->decoded_format)
    return KIRINO_AGAIN;
  const auto &format = *d->decoded_format;
  *out = {d->track.id,
          d->track.codec,
          d->track.configuration_revision,
          d->epoch,
          format.format_id,
          kirino::catalog::codec_metadata(d->context->codec_id, format.profile, format.level,
                                          KIRINO_EVIDENCE_DECODED),
          kirino::catalog::frame_rate(format.nominal_frame_rate, KIRINO_EVIDENCE_DECODED),
          format.bit_depth,
          format.field_order,
          format.video_decode_mode};
  return KIRINO_OK;
}

KirinoStatus kirino_decoder_send(KirinoDecoder *d, const KirinoPacket *p) {
  if (!d)
    return KIRINO_INVALID_DATA;
  auto result = boundary([&] { return d->send(p); });
  if (result == KIRINO_NO_MEMORY && d->failure.reason == KIRINO_DECODE_REASON_NONE)
    d->failure = {KIRINO_DECODE_ALLOCATION_FAILED, AVERROR(ENOMEM), false};
  return result;
}

KirinoStatus kirino_decoder_receive(KirinoDecoder *d, KirinoFrame **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d)
    return KIRINO_INVALID_DATA;
  auto result = boundary([&] { return d->receive(out); });
  if (result == KIRINO_NO_MEMORY && d->failure.reason == KIRINO_DECODE_REASON_NONE)
    d->failure = {KIRINO_DECODE_ALLOCATION_FAILED, AVERROR(ENOMEM), false};
  return result;
}

KirinoStatus kirino_decoder_drain(KirinoDecoder *d) {
  if (!d)
    return KIRINO_INVALID_DATA;
  auto result = boundary([&] { return d->drain(); });
  if (result == KIRINO_NO_MEMORY && d->failure.reason == KIRINO_DECODE_REASON_NONE)
    d->failure = {KIRINO_DECODE_ALLOCATION_FAILED, AVERROR(ENOMEM), false};
  return result;
}

void kirino_decoder_reset(KirinoDecoder *d, uint64_t epoch) {
  if (d)
    d->reset(epoch);
}

void kirino_decoder_destroy(KirinoDecoder *d) { delete d; }

KirinoStatus kirino_frame_audio_mix(const KirinoFrame *f, KirinoAudioMix *out) {
  if (!f || !out || f->view.kind != KIRINO_MEDIA_AUDIO)
    return KIRINO_INVALID_DATA;
  *out = f->mix;
  return KIRINO_OK;
}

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
