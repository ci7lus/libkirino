// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "demux/demux_internal.hpp"
#include "timestamp_domain.hpp"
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
};

KirinoStatus status(int);
void describe_audio(KirinoFrame &, size_t);
void describe_video(KirinoFrame &, size_t);
} // namespace kirino::decode

struct KirinoFrame {
  std::atomic<unsigned> references{1};
  AVFrame *native = nullptr;
  KirinoFrameView view{};
  std::array<KirinoPlaneView, 8> planes{};
  std::array<KirinoAudioChannel, 8> channels{};

  ~KirinoFrame() { av_frame_free(&native); }
};

struct KirinoDecoder {
  KirinoTrackView track;
  std::vector<uint8_t> extra;
  KirinoDecodeConfig config;
  AVCodecContext *context = nullptr;
  uint64_t epoch = 0, format_id = 0;
  bool draining = false;
  kirino::time::TimestampNormalizer timestamps;
  std::optional<std::array<int64_t, 32>> format;
  KirinoTime next_pts{};
  KirinoDecoder(const KirinoTrackView &, KirinoDecodeConfig);

  ~KirinoDecoder() { avcodec_free_context(&context); }

  KirinoStatus initialize();
  KirinoStatus send(const KirinoPacket *);
  KirinoStatus receive(KirinoFrame **);
  KirinoStatus drain();
  void reset(uint64_t);
  void timing(KirinoFrame &);
};
