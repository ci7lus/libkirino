// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "aac_presentation.hpp"
#include "catalog/catalog_internal.hpp"
#include "io/source_internal.hpp"
#include "kirino/demux.h"
#include "mmt/parser.hpp"
#include "mmt_demux.hpp"
#include "timing/dvr_clock.hpp"
#include "timing/recording_observation.hpp"
#include "timing/track_bitrate.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

namespace kirino::analysis {
struct Content;
struct Budget;
} // namespace kirino::analysis

namespace kirino::demux {
struct TsHevcProbeTarget {
  uint16_t pid;
};

KirinoStatus open_ts_window(KirinoInput &, const KirinoDemuxConfig &, TsHevcProbeTarget,
                            KirinoDemux **);
inline constexpr uint64_t default_prepare_bytes = 16 * 1024 * 1024;
inline constexpr uint32_t default_prepare_milliseconds = 5000;

inline constexpr std::optional<uint32_t>
remaining_prepare_milliseconds(uint32_t limit, std::chrono::steady_clock::duration elapsed) {
  const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  if (spent >= limit)
    return std::nullopt;
  return limit - static_cast<uint32_t>(spent);
}

inline uint64_t byte_seek_preroll(uint64_t recovery_bytes) {
  return std::min<uint64_t>(4 * 1024 * 1024, recovery_bytes / 2);
}

inline uint64_t byte_seek_begin(uint64_t requested, uint64_t recovery_bytes) {
  const auto back = byte_seek_preroll(recovery_bytes);
  return requested > back ? requested - back : 0;
}
struct HeaderInspection;

struct HeaderInspectionDeleter {
  void operator()(HeaderInspection *) const;
};
} // namespace kirino::demux

namespace kirino::demux {
struct RunBudget {
  std::atomic<size_t> bytes{0};
};

struct Run {
  KirinoDemuxRunView view{};
  std::vector<uint8_t> configuration;
  // MMT runs borrow their track view's codec and transport bytes from here.
  std::shared_ptr<const mmt::TrackConfiguration> mmt_configuration;
  unsigned stream_index = 0;
  bool retired = false, sealing = false, closed = false;
  int64_t cutoff_offset = -1, retirement_offset = -1;
  KirinoDemuxRunEndReason end_reason = KIRINO_RUN_END_SOURCE_END;
  uint64_t retirement_acquisition = 0;
  std::shared_ptr<RunBudget> budget;
  size_t owned_bytes = 0;

  ~Run() {
    if (budget)
      budget->bytes.fetch_sub(owned_bytes, std::memory_order_relaxed);
  }
};
} // namespace kirino::demux

struct KirinoPacket {
  std::atomic<unsigned> references{1};
  AVPacket *native = nullptr;
  KirinoPacketView view{};

  KirinoSourcePosition source_position() const { return {view.observation, view.physical_offset}; }

  std::shared_ptr<const kirino::demux::Run> run;
  std::shared_ptr<const KirinoClockEvidence> clock;
  std::shared_ptr<const kirino::mmt::Reservation> mmt_reservation;
  std::shared_ptr<const kirino::mmt::Sample> mmt_sample;

  ~KirinoPacket() { av_packet_free(&native); }
};

namespace kirino::demux {
inline constexpr size_t mmt_packet_storage_bytes = sizeof(KirinoPacket) + 256;
}

struct KirinoCatalog {
  std::atomic<unsigned> references{1};
  KirinoCatalogView view{};
  std::vector<KirinoServiceView> services;
  std::vector<KirinoTrackView> tracks;
  std::vector<std::vector<uint8_t>> configs;
  std::shared_ptr<const kirino::mmt::Reservation> mmt_reservation;
  std::shared_ptr<const kirino::mmt::Information> mmt_information;
};

struct KirinoDemux {
  std::unique_ptr<kirino::timing::TrackBitrates> bitrates;
  kirino::SourceIO io;
  KirinoDemuxConfig config;
  uint32_t preroll_read_milliseconds = 0;

  uint32_t read_timeout_milliseconds() const noexcept {
    return preroll_read_milliseconds ? preroll_read_milliseconds : config.max_recovery_milliseconds;
  }

  kirino::selection::Intent selection;
  uint16_t requested_sid = 0;
  KirinoServiceSelectionInfo selection_info() const;
  KirinoStatus begin_byte_preroll(uint64_t extra_bytes, bool already_positioned,
                                  uint64_t &read_limit);
  KirinoStatus seek_byte(uint64_t, KirinoByteSeekResult *, std::optional<uint64_t> ts_preroll = {});
  void invalidate_seek();
  std::optional<KirinoDVRClockBinding> dvr_binding;
  std::optional<kirino::time::DVRClock> dvr_time;
  std::shared_ptr<kirino::analysis::Budget> catalog_budget;
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input{nullptr,
                                                                      kirino_input_release};
  std::unique_ptr<kirino::demux::MMTDemux> mmt;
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
  using StreamShape = std::array<int64_t, 21>;
  std::array<StreamShape, 256> media_shapes;
  size_t media_shape_count = 0;
  uint64_t media_si_revision = 0, media_acquisition = 0, media_revision = 0;
  std::array<kirino::demux::AacTrackHeader, 256> audio_headers{};
  uint64_t audio_header_revision = 0, media_audio_header_revision = 0;
  const kirino::demux::AacPresentation *observe_audio_header(KirinoTrackID, const AVPacket &);
  void observe_header_audio(const AVPacket &);
  uint16_t media_service = 0;
  int media_pmt_pid = -1, media_pmt_version = -1;
  size_t media_program_count = 0;
  std::array<unsigned, 256> media_program_indexes{};
  kirino::timing::RecordingObservation timing;
  std::optional<KirinoRecordingTimeInfo> probed_time;
  mutable std::optional<KirinoRecordingTimeInfo> time_cache;
  bool timing_inspection = false;
  enum class EndpointFailureEvidence {
    none,
    incomplete_roster,
    incompatible_roster,
    timestamp_discontinuity
  };
  EndpointFailureEvidence endpoint_failure = EndpointFailureEvidence::none;
  bool catalog_inspection = true;
  bool share_analysis_budget = false;
  size_t header_initial_packets = 4096, header_packets_read = 0;
  std::unique_ptr<kirino::demux::HeaderInspection, kirino::demux::HeaderInspectionDeleter> headers;
  std::optional<int64_t> timestamp_offset90k;
  KirinoStatus map_packet_time(AVPacket &);
  void observe_timing(const AVPacket &);
  KirinoRecordingTimeInfo recording_time_info() const;
  int64_t catalog_position = -1;
  uint64_t media_next_boundary = UINT64_MAX;
  std::shared_ptr<const kirino::analysis::Content> media_programs;
  KirinoObservationID media_programs_observation{};
  std::shared_ptr<kirino::demux::RunBudget> run_budget =
      std::make_shared<kirino::demux::RunBudget>();
  std::vector<std::shared_ptr<kirino::demux::Run>> runs;

  struct ClosedRun {
    uint64_t id;
    unsigned stream_index;
    bool recyclable;
    std::weak_ptr<const kirino::demux::Run> owner;
  };

  std::vector<ClosedRun> closed_runs;
  std::shared_ptr<const kirino::demux::Run> inventory_owner;
  std::deque<KirinoDemuxRunEnd> run_ends;
  uint64_t next_decode_order = 0;
  uint64_t next_run_id = 1, acquisition_nanoseconds = 0, late_counter_origin = 0;
  std::optional<std::chrono::steady_clock::time_point> acquiring_since;
  bool acquisition_suspended = false, acquisition_active = false;
  void acquire_begin();
  void acquire_end();
  void suspend_acquisition(bool);
  uint64_t acquisition_elapsed() const;
  KirinoStatus admit_buffer(KirinoMediaKind, uint64_t bytes, uint64_t new_run_bytes = 0,
                            const AVPacket *packet = nullptr);
  KirinoStatus admit_run_storage(const AVStream &, const AVPacket *);
  void refresh_runs(const AVPacket *packet = nullptr);
  std::shared_ptr<kirino::demux::Run> packet_run(const AVPacket &);
  void close_run(kirino::demux::Run &, KirinoDemuxRunEndReason);
  void release_closed_run(uint64_t);
  void collect_closed_runs();
  size_t run_count();
  KirinoStatus run_at(size_t, KirinoDemuxRunView *);
  KirinoStatus seal_run(uint64_t);
  KirinoStatus run_buffer_info(uint64_t, KirinoDemuxRunBufferInfo *);
  KirinoStatus set_run_buffer_limit(uint64_t, uint64_t);
  int read_sealed_packet(AVPacket *);
  void invalidate_runs(KirinoDemuxRunEndReason);
  explicit KirinoDemux(const KirinoSource &, const KirinoDemuxConfig *);
  explicit KirinoDemux(KirinoInput &, const KirinoDemuxConfig *);
  ~KirinoDemux();
  KirinoStatus initialize(std::optional<kirino::demux::TsHevcProbeTarget> = std::nullopt);
  KirinoStatus next(KirinoPacket **);
  KirinoStatus read_packet(KirinoPacket **);
  enum class SeekIO { buffered, direct };
  KirinoStatus seek(KirinoTime, KirinoTime *, uint32_t lookup_milliseconds = 0,
                    SeekIO = SeekIO::buffered);
  std::unique_ptr<KirinoCatalog> catalog();
  bool catalog_changed(const KirinoCatalog &) const noexcept;
  KirinoMediaCatalog *media_catalog();
  KirinoStatus inspect_headers();
  KirinoStatus inspect_header_packet();
  KirinoStatus read_header_packet();
  bool timing_endpoint_ready() const;
  KirinoStatus error(int) const noexcept;

private:
  bool byte_seek_preroll = false;
  uint64_t byte_seek_allowance = 0;
  AVProgram *selected() const noexcept;
};
