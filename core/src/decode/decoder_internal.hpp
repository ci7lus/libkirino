// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "demux/demux_internal.hpp"
#include "multichannel_audio.hpp"
#include "timing/timestamp_domain.hpp"
#include "video_budget.hpp"
#include <kirino/decode.h>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
}
#include <array>
#include <optional>

namespace kirino::decode {
using Error = kirino::api::Error;

struct PacketTime {
  KirinoTime pts, dts, duration;
  uint64_t epoch;
  KirinoSourcePosition source_position;
  std::shared_ptr<const KirinoClockEvidence> clock;
  std::shared_ptr<VideoLease> image;
};

KirinoStatus status(int);
void describe_audio(KirinoFrame &, size_t);
void describe_video(KirinoFrame &, size_t);
void configure_video_storage(KirinoDecoder &);
// Frame view fields compared for format_id, then the decoded channel order.
inline constexpr size_t format_fields = 19;
using FormatSignature = std::array<int64_t, format_fields + kirino::max_audio_channels>;

struct DecodedFormatObservation {
  uint64_t format_id;
  int profile, level;
  AVRational nominal_frame_rate;
  int32_t bit_depth;
  KirinoFieldOrder field_order;
  KirinoVideoDecodeMode video_decode_mode;
};
} // namespace kirino::decode

struct KirinoDecoder {
  KirinoTrackView track;
  std::vector<uint8_t> extra;
  KirinoDecodeConfig config;
  AVCodecContext *context = nullptr;
  uint64_t epoch = 0, format_id = 0;
  bool draining = false;
  kirino::time::TimestampNormalizer timestamps;
  std::optional<kirino::decode::FormatSignature> format;
  std::optional<kirino::decode::DecodedFormatObservation> decoded_format;
  KirinoTime next_pts{};
  kirino::decode::MixTracker mix;
  std::shared_ptr<kirino::decode::VideoBudgetState> images;
  std::shared_ptr<kirino::decode::VideoLease> context_storage;
  AVVideoStorageHooks storage_hooks{};
  KirinoDecodeFailure failure{};
  bool hardware_session = false;
  KirinoDecoder(const KirinoTrackView &, KirinoDecodeConfig);

  ~KirinoDecoder() {
    avcodec_free_context(&context);
    std::vector<uint8_t>().swap(extra);
    context_storage.reset();
  }

  KirinoStatus initialize();
  KirinoStatus send(const KirinoPacket *);
  KirinoStatus receive(KirinoFrame **);
  KirinoStatus drain();
  void reset(uint64_t);
  void timing(KirinoFrame &);
  int resource_failure(int, KirinoDecodeReason = KIRINO_DECODE_RESOURCE_LIMIT);
  KirinoStatus recover_storage_failure();
  KirinoStatus decode_status(int) const;
};
