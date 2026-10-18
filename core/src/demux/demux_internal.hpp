// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "io/source_internal.hpp"
#include "kirino/demux.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#include <array>
#include <atomic>
#include <memory>
#include <vector>

struct KirinoPacket {
  std::atomic<unsigned> references{1};
  AVPacket *native = nullptr;
  KirinoPacketView view{};

  ~KirinoPacket() { av_packet_free(&native); }
};

struct KirinoCatalog {
  std::atomic<unsigned> references{1};
  KirinoCatalogView view{};
  std::vector<KirinoServiceView> services;
  std::vector<KirinoTrackView> tracks;
  std::vector<std::vector<uint8_t>> configs;
};

struct KirinoDemux {
  kirino::SourceIO io;
  KirinoDemuxConfig config;
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input{nullptr,
                                                                      kirino_input_release};
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> analysis{
      nullptr, kirino_analysis_destroy};
  AVFormatContext *format = nullptr;
  AVIOContext *avio = nullptr;
  uint16_t selected_service = 0;
  uint64_t epoch = 0;
  std::array<int64_t, 8192> decode_times;
  std::unique_ptr<KirinoPacket> pending;
  explicit KirinoDemux(const KirinoSource &, const KirinoDemuxConfig *);
  ~KirinoDemux();
  KirinoStatus initialize();
  KirinoStatus next(KirinoPacket **);
  KirinoStatus seek(KirinoTime, KirinoTime *);
  std::unique_ptr<KirinoCatalog> catalog() const;
  bool catalog_changed(const KirinoCatalog &) const noexcept;
  KirinoStatus error(int) const noexcept;

private:
  AVProgram *selected() const noexcept;
};
