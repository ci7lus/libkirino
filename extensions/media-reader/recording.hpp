// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <CoreMedia/CoreMedia.h>
#include <array>
#include <kirino/decode.h>
#include <kirino/input.h>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace kirino::media_reader {
inline constexpr uint64_t max_ts_recovery_bytes = 8 * 1024 * 1024;
inline constexpr size_t max_recording_read_bytes = 32 * 1024 * 1024;

enum class TrackKind { video, audio };

struct Sample {
  CMTime presentation, decode, duration;
  bool random_access, depends_on_others, is_depended_on_by_others;
  bool partial_sync = false;
  bool decode_preroll = false;
  int64_t source_offset = -1;
  uint64_t source_end = 0;
  std::optional<std::array<uint8_t, 32>> source_audio_digest;

  std::span<const uint8_t> bytes() const noexcept { return payload_; }

  size_t first_index() const noexcept { return first_index_; }

  size_t sample_count() const noexcept { return count_; }

private:
  friend class Track;
  friend struct RecordingBuilder;
  std::vector<uint8_t> payload_;
  size_t first_index_ = 0, count_ = 1, format_index_ = 0;
};

class Track {
public:
  CMFormatDescriptionRef format() const noexcept;
  std::span<const Sample> samples() const noexcept;
  std::span<const size_t> presentation_order() const noexcept;
  bool requires_reordering() const noexcept;
  bool is_pcm() const noexcept;
  size_t sample_count() const noexcept;
  size_t first_contiguous_decode_index() const noexcept;
  size_t decode_index(size_t ordered_index, bool presentation) const noexcept;
  size_t presentation_index(size_t decode_index) const noexcept;
  const Sample &sample_block(size_t decode_index) const noexcept;
  CMTime timestamp(size_t decode_index, bool presentation) const noexcept;
  CMTime sample_duration(size_t decode_index) const noexcept;
  CMFormatDescriptionRef sample_format(size_t decode_index) const noexcept;
  size_t format_count() const noexcept;
  CMFormatDescriptionRef format_at(size_t index) const noexcept;
  // Owned result; a null result means invalid index or buffer creation failure.
  [[nodiscard]] CMSampleBufferRef copy_sample_buffer(size_t decode_index) const;
  [[nodiscard]] CMSampleBufferRef copy_sample_buffer(size_t first, size_t last) const;

private:
  friend struct RecordingBuilder;

  struct ReleaseFormat {
    void operator()(CMFormatDescriptionRef format) const noexcept { CFRelease(format); }
  };

  using Format = std::unique_ptr<std::remove_pointer_t<CMFormatDescriptionRef>, ReleaseFormat>;
  [[nodiscard]] CMSampleBufferRef copy_pcm_buffer(size_t first, size_t last) const;
  std::vector<Format> formats_;
  std::vector<Sample> samples_;
  std::vector<size_t> presentation_order_;
  size_t sample_count_ = 0;
  size_t first_contiguous_decode_index_ = 0;
  bool pcm_ = false;
  bool requires_reordering_ = false;
};

struct AudioMixKey {
  int64_t source_offset;
  uint64_t source_end;
  std::array<uint8_t, 32> digest;
  CMTime access_unit_time, frame_time;
  int32_t sample_rate, sample_count;
  KirinoSampleFormat sample_format;
  bool planar;
  std::array<KirinoAudioChannel, 24> channel_order;
  bool operator==(const AudioMixKey &) const noexcept;
};

struct AudioMixCheckpoint {
  AudioMixKey key;
  KirinoAudioMix mix;
};

class Recording {
public:
  const Track &track(TrackKind kind) const noexcept;
  CMTime duration() const noexcept;

  std::span<const AudioMixCheckpoint> mix_checkpoints() const noexcept { return mix_checkpoints_; }

private:
  friend struct RecordingBuilder;
  std::array<Track, 2> tracks_;
  std::vector<AudioMixCheckpoint> mix_checkpoints_;
  CMTime duration_ = kCMTimeInvalid;
};

struct OpenResult {
  KirinoStatus status;
  std::unique_ptr<const Recording> recording;
};

// Synchronous, finite source initially at offset zero. The source must report
// KIRINO_SOURCE_CHANGED if its contents change without a change of length.
// The result owns its sample data and needs no further source reads.
[[nodiscard]] OpenResult open_recording(const KirinoSource &source);

struct AdtsCoreFormat {
  uint32_t sample_rate, channel_configuration;
  uint8_t profile;
  bool mpeg2;
  bool operator==(const AdtsCoreFormat &) const = default;
};

struct AdtsRestartHint {
  AdtsCoreFormat core;
  uint8_t required_flags;
};

struct RecordingTrack {
  KirinoTrackID id;
  KirinoCodec codec;
  std::optional<uint16_t> component_tag;
  std::optional<uint16_t> ts_pid;
};

struct RecordingIdentity {
  std::shared_ptr<KirinoSourceIdentity> source;
  KirinoServiceID service;
  std::array<RecordingTrack, 2> tracks;
  CMTime origin;
  uint64_t length;
  KirinoInputOuter outer;
  int64_t first_video_offset;
  CMTime first_video_decode;
  std::optional<AdtsRestartHint> adts_restart;
  std::optional<uint16_t> ts_hevc_pid;
  std::optional<int64_t> mmt_timeline_origin_us;
};

struct PCMFrameTarget {
  int64_t block_offset;
  CMTime block_decode;
  size_t frame_offset;
  uint64_t advance;
};

struct WindowTarget {
  CMTime time;
  TrackKind track;
  bool presentation;
  bool include_next_video_sample = false;
  CMTime pcm_through = kCMTimeInvalid;
  bool stop_at_pcm_target = false;
  std::optional<PCMFrameTarget> pcm_frames = std::nullopt;
  bool stop_at_video_target = false;
  size_t gop_read_limit = 0;
};

enum class RecordingFormats { all, transport, mmts };

struct WindowRequest {
  std::shared_ptr<const RecordingIdentity> identity;
  std::optional<uint64_t> byte_offset = std::nullopt;
  bool read_through_end = false;
  std::optional<CMTime> presentation_time = std::nullopt;
  std::optional<WindowTarget> target = std::nullopt;
  std::optional<uint64_t> byte_preroll = std::nullopt;
  std::span<const AudioMixCheckpoint> mix_checkpoints{};
  RecordingFormats formats = RecordingFormats::all;
};

struct WindowResult {
  KirinoStatus status;
  std::unique_ptr<const Recording> recording;
  std::shared_ptr<const RecordingIdentity> identity;
  uint64_t physical_start = 0;
  bool confirmed_end = false;
  bool ts_pid_changed = false;
};

// Each acquisition takes an independent source cursor at offset zero. Subsequent
// acquisitions use the same identity and original time origin. Either a byte
// offset or a TS presentation time can locate a window. The physical start is
// the byte seek's pre-roll offset, or zero without a byte seek. A request to
// read through the end fails if it cannot prove the tail in budget.
[[nodiscard]] WindowResult open_recording_window(const KirinoSource &, const WindowRequest &);
} // namespace kirino::media_reader
