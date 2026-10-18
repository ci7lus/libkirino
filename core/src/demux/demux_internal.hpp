// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "catalog/catalog_internal.hpp"
#include "io/source_internal.hpp"
#include "kirino/demux.h"
#include "timing/recording_observation.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace kirino::analysis {
struct Content;
struct Budget;
} // namespace kirino::analysis

namespace kirino::demux {
struct HeaderInspection;

struct HeaderInspectionDeleter {
  void operator()(HeaderInspection *) const;
};
} // namespace kirino::demux

struct KirinoPacket {
  std::atomic<unsigned> references{1};
  AVPacket *native = nullptr;
  KirinoPacketView view{};
  std::shared_ptr<const KirinoClockEvidence> clock;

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
  std::shared_ptr<kirino::analysis::Budget> catalog_budget;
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
  std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> media_cache{
      nullptr, kirino_media_catalog_release};
  using StreamShape = std::array<int64_t, 17>;
  std::array<StreamShape, 256> media_shapes;
  size_t media_shape_count = 0;
  uint64_t media_si_revision = 0, media_acquisition = 0, media_revision = 0;
  uint16_t media_service = 0;
  int media_pmt_pid = -1, media_pmt_version = -1;
  size_t media_program_count = 0;
  std::array<unsigned, 256> media_program_indexes{};
  kirino::timing::RecordingObservation timing;
  std::optional<KirinoRecordingTimeInfo> probed_time;
  mutable std::optional<KirinoRecordingTimeInfo> time_cache;
  bool timing_inspection = false;
  bool share_analysis_budget = false;
  size_t header_initial_packets = 4096;
  std::unique_ptr<kirino::demux::HeaderInspection, kirino::demux::HeaderInspectionDeleter> headers;
  void observe_timing(const AVPacket &);
  KirinoRecordingTimeInfo recording_time_info() const;
  int64_t catalog_position = -1;
  uint64_t media_next_boundary = UINT64_MAX;
  std::shared_ptr<const kirino::analysis::Content> media_programs;
  KirinoObservationID media_programs_observation{};
  explicit KirinoDemux(const KirinoSource &, const KirinoDemuxConfig *);
  ~KirinoDemux();
  KirinoStatus initialize();
  KirinoStatus next(KirinoPacket **);
  KirinoStatus read_packet(KirinoPacket **);
  KirinoStatus seek(KirinoTime, KirinoTime *);
  std::unique_ptr<KirinoCatalog> catalog() const;
  bool catalog_changed(const KirinoCatalog &) const noexcept;
  KirinoMediaCatalog *media_catalog();
  KirinoStatus inspect_headers();
  KirinoStatus inspect_header_packet();
  KirinoStatus read_header_packet();
  KirinoStatus error(int) const noexcept;

private:
  AVProgram *selected() const noexcept;
};
