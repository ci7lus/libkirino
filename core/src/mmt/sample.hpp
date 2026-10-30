// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "catalog/mmt_identity.hpp"
#include "kirino/catalog.h"
#include "storage/retained_budget.hpp"
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kirino::mmt {
struct Range {
  uint64_t begin, end;
  bool operator==(const Range &) const = default;
};

struct MappingReceipt {
  Range range{};
  uint16_t source_packet_id = 0;
  uint8_t table_version = 0;
  bool operator==(const MappingReceipt &) const = default;
};

struct SourceTiming {
  uint64_t ntp = 0;
  int64_t pts_offset = 0, dts_offset = 0;
  uint32_t timescale = 0;
  uint64_t access_unit_index = 0;
  uint8_t leap_indicator = 0;
  int64_t applied_leap_correction = 0;
  MappingReceipt timestamp_receipt{}, extended_timestamp_receipt{};
  std::optional<uint32_t> sample_number;
  bool index_from_sample_number = false;
  std::optional<Range> mpu_head;
  bool ordinal_qualified = false;
  bool initial_media_head = false;
};

struct ByteLimit {
  size_t bytes, objects;
};

struct Limits {
  ByteLimit parser{64 * 1024 * 1024, 256};
  ByteLimit catalog{8 * 1024 * 1024, 256};
  ByteLimit samples{64 * 1024 * 1024, 64};
  ByteLimit index{8 * 1024 * 1024, 65536};
  ByteLimit captions{16 * 1024 * 1024, 64};
  ByteLimit caller_retention{128 * 1024 * 1024, 1024};
  size_t max_identity_bytes = 1024;
  size_t max_configuration_bytes = 1024 * 1024;
  size_t max_payload_bytes = 16 * 1024 * 1024;
  size_t max_resource_bytes = 4 * 1024 * 1024;
  size_t max_subtitle_resources = 32;
  size_t max_metadata_bytes = 1024 * 1024;
  size_t max_channel_positions = 32;
  size_t max_parser_allocations = 4096;
  size_t max_information_subjects = 64, max_information_sections = 256,
         max_information_events = 256;
};
enum class StorageKind { parser, catalog, sample, index, caption, count };

struct Usage {
  size_t bytes = 0, objects = 0, peak_bytes = 0;
};
struct BudgetState;
class Reservation;

class Budget {
  friend class Sample;
  friend class TrackConfiguration;
  friend class ParserStorage;
  std::shared_ptr<BudgetState> state_;
  std::shared_ptr<Reservation> reserve_impl(StorageKind, size_t, size_t);
  std::shared_ptr<Reservation> reserve_parser_storage(size_t);
  void grow_parser_storage(Reservation &, size_t);
  void shrink_parser_storage(Reservation &, size_t) noexcept;

public:
  explicit Budget(const Limits & = {}, std::shared_ptr<storage::RetainedBudget> = {});
  const Limits &limits() const;
  Usage usage() const;
  Usage usage(StorageKind) const;
  size_t available_bytes(StorageKind) const;
  std::shared_ptr<const Reservation> reserve(StorageKind, size_t bytes, size_t caption_bytes = 0);
};
enum class HDRKind { mastering_display, content_light, dynamic };

struct HDRMetadata {
  HDRKind kind;
  std::vector<uint8_t> bytes;
};

struct SubtitleConfiguration {
  uint8_t tag = 0, info_version = 0, type = 0, format = 0;
  uint8_t operation_mode = 0, timing_mode = 0, display_mode = 0;
  uint8_t resolution = 0, compression_type = 0, reference_start_leap_indicator = 0;
  std::optional<uint32_t> start_mpu_sequence_number;
  std::optional<uint64_t> reference_start_ntp;
  bool operator==(const SubtitleConfiguration &) const = default;
};

struct AudioConfiguration {
  uint8_t stream_content = 0, component_type = 0, stream_type = 0, simulcast_group_tag = 0;
  bool es_multi_lingual = false;
  uint8_t quality_indicator = 0, sampling_rate_code = 0;
  uint16_t component_tag = 0;
  bool operator==(const AudioConfiguration &) const = default;
};

struct PresentationRegion {
  uint32_t mpu_sequence_number = 0;
  uint8_t layout_number = 0, region_number = 0;
  bool operator==(const PresentationRegion &) const = default;
};

struct AssetProvenance {
  uint8_t identifier_type = 0;
  uint32_t scheme = 0;
  bool operator==(const AssetProvenance &) const = default;
};

class TrackConfiguration {
  friend class Sample;
  std::shared_ptr<const Reservation> reservation_;

public:
  struct Description {
    KirinoTrackID track{};
    KirinoServiceID service{};
    KirinoObservationID observation{};
    uint64_t revision = 0;
    KirinoCodec codec = KIRINO_CODEC_UNKNOWN;
    KirinoMediaKind kind = KIRINO_MEDIA_UNKNOWN;
    KirinoPayloadFormat framing = KIRINO_PAYLOAD_UNKNOWN;
    int32_t time_base_num = 0, time_base_den = 0;
    KirinoVideoMetadata video{};
    uint8_t bit_depth = 0;
    KirinoChromaLocation chroma = KIRINO_CHROMA_UNKNOWN;
    KirinoAudioMetadata audio{};
    KirinoCaptionFormat caption_format = KIRINO_CAPTION_FORMAT_UNKNOWN;
    KirinoCaptionProfile caption_profile = KIRINO_CAPTION_PROFILE_UNKNOWN;
    KirinoCaptionPlane caption_plane = KIRINO_CAPTION_PLANE_UNKNOWN;
    std::optional<uint16_t> component_tag;
    std::optional<AudioConfiguration> mmt_audio;
    std::optional<AssetProvenance> mmt_asset;
    std::optional<SubtitleConfiguration> subtitle;
  };

  struct HDRView {
    HDRKind kind;
    std::span<const uint8_t> bytes;
  };

  struct View {
    Description description;
    ContextKey context;
    uint16_t packet_id = 0;
    std::span<const uint8_t> package, asset, codec;
    std::span<const HDRView> hdr;
    std::span<const KirinoAudioChannel> channel_positions;
    std::span<const KirinoLanguageView> languages;
    std::span<const PresentationRegion> presentation_regions;
  };

  struct Data {
    Description description;
    catalog::MMTTrackKey transport;
    uint16_t packet_id = 0;
    std::vector<uint8_t> codec;
    std::vector<HDRMetadata> hdr;
    std::vector<KirinoAudioChannel> channel_positions;
    std::vector<KirinoLanguageView> languages;
    std::vector<PresentationRegion> presentation_regions;
  };

  const Data data;
  size_t storage_bytes() const noexcept;
  KirinoTrackView track_view() const;
  static bool equivalent(const Data &, const Data &);
  KirinoStatus copy_for_index(Budget &, std::shared_ptr<const TrackConfiguration> &) const;
  static KirinoStatus copy(const View &, Budget &, std::shared_ptr<const TrackConfiguration> &);
  TrackConfiguration(const TrackConfiguration &) = delete;
  TrackConfiguration &operator=(const TrackConfiguration &) = delete;

private:
  TrackConfiguration(Data, std::shared_ptr<const Reservation>);
};
class Index;

class ResumeProof {
  friend class Index;
  KirinoObservationID observation_{};
  Range range_{};
  KirinoTrackID track_{};
  uint64_t revision_ = 0;
  std::shared_ptr<const Reservation> reservation_;
  ResumeProof() = default;

public:
  KirinoObservationID observation() const { return observation_; }

  Range raw_range() const { return range_; }

  KirinoTrackID track() const { return track_; }

  uint64_t configuration_revision() const { return revision_; }
};

struct SubtitleResource {
  uint8_t subsample_number, data_type;
  std::vector<uint8_t> bytes;
};

class Sample {
  std::shared_ptr<const Reservation> reservation_;

public:
  struct Header {
    KirinoObservationID observation{};
    KirinoTrackID track{};
    uint64_t configuration_revision = 0, epoch = 0;
    KirinoTime pts{}, dts{}, duration{};
    uint64_t decode_order = 0;
    bool random_access = false, discontinuity = false, corrupt = false;
    std::optional<Range> input_range;
    std::optional<uint64_t> parse_dependency_end;
    std::optional<SourceTiming> source_timing;
    std::optional<uint64_t> restart_candidate;
    std::optional<KirinoTime> source_ntp, subtitle_reference_start_pts;
    std::optional<uint32_t> mpu_sequence_number;
    std::optional<uint8_t> subtitle_timing_mode;
  };

  struct ResourceView {
    uint8_t subsample_number, data_type;
    std::span<const uint8_t> bytes;
  };

  struct BodyView {
    std::span<const uint8_t> payload;
    std::span<const ResourceView> resources;
  };

  struct StorageCost {
    size_t bytes, resource_bytes;
  };

  static StorageCost storage_cost(size_t payload_bytes, size_t resource_count,
                                  size_t resource_bytes);
  size_t storage_bytes() const noexcept;
  const Header header;
  const std::shared_ptr<const TrackConfiguration> configuration;
  const std::vector<uint8_t> payload;
  const std::vector<SubtitleResource> resources;
  const std::shared_ptr<const ResumeProof> resume;
  static KirinoStatus copy(Header, std::shared_ptr<const TrackConfiguration>, BodyView,
                           std::shared_ptr<const ResumeProof>, Budget &,
                           std::shared_ptr<const Sample> &);
  Sample(const Sample &) = delete;
  Sample &operator=(const Sample &) = delete;

private:
  Sample(Header, std::shared_ptr<const TrackConfiguration>, std::vector<uint8_t>,
         std::vector<SubtitleResource>, std::shared_ptr<const ResumeProof>,
         std::shared_ptr<const Reservation>);
};
} // namespace kirino::mmt
