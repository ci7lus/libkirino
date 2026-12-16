// SPDX-License-Identifier: MPL-2.0
#include "recording.hpp"
#include "annex_b.hpp"
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "audio_downmix.hpp"
#include "demux/adts_inspection.hpp"
#include "demux/demux_internal.hpp"
#include "mmt/latm.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <CoreVideo/CVImageBuffer.h>
#include <algorithm>
#include <kirino/demux.h>
#include <kirino/input.h>
#include <limits>
#include <numeric>
#include <optional>
#include <tuple>
#include <utility>

namespace kirino::media_reader {
namespace {
constexpr size_t max_bytes = max_recording_read_bytes;
constexpr size_t max_samples = 512;
constexpr size_t window_samples = 128;
constexpr size_t window_bytes = 12 * 1024 * 1024;
constexpr size_t byte_window_bytes = 22 * 1024 * 1024;
constexpr size_t mmt_head_bytes = 17 * 1024 * 1024;
constexpr size_t pcm_window_bytes = max_bytes - 1024 * 1024;
constexpr size_t max_formats = 32;
using Bytes = std::span<const uint8_t>;

template <class T, auto Release> using Handle = std::unique_ptr<T, decltype(Release)>;

struct ReleaseCF {
  void operator()(CFTypeRef value) const noexcept { CFRelease(value); }
};
template <class Ref> using CFHandle = std::unique_ptr<std::remove_pointer_t<Ref>, ReleaseCF>;

class MeteredSource {
public:
  MeteredSource(KirinoSource source, KirinoSourceInfo info) : source_(source), initial_(info) {
    source_.retain(source_.context);
  }

  ~MeteredSource() { source_.release(source_.context); }

  KirinoSource borrowed_callbacks() {
    return {this,
            [](void *context) {
              auto &self = *static_cast<MeteredSource *>(context);
              self.check_info();
              return self.initial_;
            },
            [](void *context, uint8_t *destination, size_t capacity) {
              return static_cast<MeteredSource *>(context)->read(destination, capacity);
            },
            [](void *context, int64_t offset, KirinoSeekWhence whence) {
              return static_cast<MeteredSource *>(context)->seek(offset, whence);
            },
            [](void *context) {
              auto &source = static_cast<MeteredSource *>(context)->source_;
              source.cancel(source.context);
            },
            [](void *) {},
            [](void *) {}};
  }

  KirinoStatus admit(uint64_t projected) {
    return projected > max_bytes ? fail(KIRINO_LIMIT) : status_;
  }

  KirinoStatus status() const { return status_; }

  size_t read_bytes() const { return read_bytes_; }

  bool at_end() const { return cursor_ == initial_.length; }

  bool complete() { return check_info() && covered_ == initial_.length; }

  bool complete_suffix(uint64_t start) {
    return check_info() && range_begin_ <= start && range_end_ == initial_.length &&
           cursor_ == initial_.length;
  }

private:
  KirinoStatus fail(KirinoStatus status) {
    if (status_ == KIRINO_OK)
      status_ = status;
    return status_;
  }

  bool check_info() {
    if (status_ != KIRINO_OK)
      return false;
    const auto info = source_.info(source_.context);
    if (!info.finite || !info.length_known || info.length != initial_.length ||
        info.seekable != initial_.seekable)
      fail(KIRINO_SOURCE_CHANGED);
    return status_ == KIRINO_OK;
  }

  KirinoReadResult read(uint8_t *destination, size_t capacity) {
    if (!check_info())
      return {status_, 0, cursor_};
    if (cursor_ == initial_.length)
      return {KIRINO_END, 0, cursor_};
    const auto request = std::min(
        {uint64_t(capacity), initial_.length - cursor_, uint64_t(max_bytes - read_bytes_)});
    if (!request)
      return {fail(KIRINO_LIMIT), 0, cursor_};
    auto result = source_.read(source_.context, destination, size_t(request));
    if (result.count > request || (result.status != KIRINO_OK && result.count))
      return {fail(KIRINO_IO_ERROR), 0, cursor_};
    read_bytes_ += result.count;
    if (!check_info())
      return {status_, 0, cursor_};
    if (result.status == KIRINO_AGAIN)
      return result;
    if (result.status != KIRINO_OK)
      return {fail(result.status == KIRINO_END ? KIRINO_IO_ERROR : result.status), 0, cursor_};
    if (!result.count)
      return {fail(KIRINO_IO_ERROR), 0, cursor_};
    if (result.physical_offset != cursor_)
      return {fail(KIRINO_SOURCE_CHANGED), 0, cursor_};
    if (cursor_ <= covered_)
      covered_ = std::max(covered_, cursor_ + result.count);
    cursor_ += result.count;
    range_end_ = std::max(range_end_, cursor_);
    return result;
  }

  KirinoSeekResult seek(int64_t offset, KirinoSeekWhence whence) {
    if (!check_info())
      return {status_, -1};
    if (!initial_.seekable || whence != KIRINO_SEEK_SET || offset < 0 ||
        uint64_t(offset) > initial_.length)
      return {KIRINO_UNSUPPORTED, -1};
    auto result = source_.seek(source_.context, offset, whence);
    if (result.status != KIRINO_OK)
      return {fail(result.status), -1};
    if (result.actual_offset != offset)
      return {fail(KIRINO_SOURCE_CHANGED), -1};
    cursor_ = uint64_t(offset);
    if (cursor_ < range_begin_ || cursor_ > range_end_)
      range_begin_ = range_end_ = cursor_;
    return result;
  }

  KirinoSource source_;
  KirinoSourceInfo initial_;
  KirinoStatus status_ = KIRINO_OK;
  uint64_t cursor_ = 0, covered_ = 0;
  uint64_t range_begin_ = 0, range_end_ = 0;
  size_t read_bytes_ = 0;
};

struct AudioConfig {
  unsigned frequency, channels, sample_rate;
  bool operator==(const AudioConfig &) const = default;

  std::array<uint8_t, 2> specific_config() const {
    return {uint8_t((2 << 3) | (frequency >> 1)),
            uint8_t(((frequency & 1) << 7) | (channels << 3))};
  }

  OSStatus make_format(CMFormatDescriptionRef *format) const {
    AudioStreamBasicDescription asbd{};
    asbd.mFormatID = kAudioFormatMPEG4AAC;
    asbd.mSampleRate = sample_rate;
    asbd.mChannelsPerFrame = channels;
    asbd.mFramesPerPacket = 1024;
    const auto asc = specific_config();
    // ES_Descriptor / DecoderConfigDescriptor / DecoderSpecificInfo /
    // SLConfigDescriptor. AudioConverter expects this wrapper around the ASC.
    const uint8_t cookie[]{0x03, 25, 0, 0, 0, 0x04, 17,   0x40, 0x15,   0,      0,    0, 0, 0,
                           0,    0,  0, 0, 0, 0,    0x05, 2,    asc[0], asc[1], 0x06, 1, 2};
    return CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, 0, nullptr, sizeof(cookie),
                                          cookie, nullptr, format);
  }
};

struct AudioUnit {
  AudioConfig config;
  Bytes payload;
};

bool incomplete_adts_frame(Bytes bytes) {
  while (const auto frame = demux::inspect_adts(bytes))
    bytes = bytes.subspan(frame->size);
  if (bytes.size() < 7 || bytes[0] != 0xff || (bytes[1] & 0xf6) != 0xf0)
    return false;
  const auto declared = size_t(((bytes[3] & 3) << 11) | (bytes[4] << 3) | (bytes[5] >> 5));
  return declared > bytes.size();
}

KirinoStatus read_adts(Bytes bytes, AudioUnit &unit) {
  const auto frame = kirino::demux::inspect_adts(bytes);
  if (!frame || frame->size != bytes.size())
    return KIRINO_INVALID_DATA;
  if ((bytes[2] >> 6) != 1 || frame->samples != 1024 ||
      (frame->channel_config != 1 && frame->channel_config != 2))
    return KIRINO_UNSUPPORTED;
  const auto frequency = unsigned((bytes[2] >> 2) & 15);
  const auto header = size_t((bytes[1] & 1) ? 7 : 9);
  unit = {{frequency, frame->channel_config, frame->sample_rate}, bytes.subspan(header)};
  return KIRINO_OK;
}

enum : uint8_t {
  picture_start = 0x00,
  user_data = 0xb2,
  sequence_start = 0xb3,
  extension_start = 0xb5,
  sequence_end = 0xb7,
  gop_start = 0xb8
};

class StartCodes {
public:
  explicit StartCodes(Bytes bytes) : bytes_(bytes), next_(find(0)) {}

  bool starts_at_zero() const { return next_ == 0; }

  bool complete() const { return next_ == bytes_.size(); }

  bool next(uint8_t &code, Bytes &payload) {
    if (bytes_.size() - next_ < 4)
      return false;
    const auto start = next_;
    next_ = find(start + 4);
    code = bytes_[start + 3];
    payload = bytes_.subspan(start + 4, next_ - start - 4);
    return true;
  }

private:
  size_t find(size_t from) const {
    constexpr uint8_t prefix[]{0, 0, 1};
    const auto found =
        std::search(bytes_.begin() + from, bytes_.end(), std::begin(prefix), std::end(prefix));
    return size_t(found - bytes_.begin());
  }

  Bytes bytes_;
  size_t next_;
};

struct Sequence {
  std::vector<uint8_t> header, extension, display;

  bool add(uint8_t code, Bytes body) {
    // Includes both optional quantizer matrices and start-code padding.
    constexpr size_t max_header_bytes = 256;
    if (body.size() > max_header_bytes)
      return false;
    std::vector<uint8_t> *destination = nullptr;
    if (code == sequence_start && header.empty() && body.size() >= 8)
      destination = &header;
    else if (code == extension_start && !header.empty() && !body.empty()) {
      const auto id = body[0] >> 4;
      if (id == 1 && extension.empty() && body.size() >= 6)
        destination = &extension;
      if (id == 2 && !extension.empty() && display.empty() && body.size() >= 5)
        destination = &display;
    }
    if (!destination)
      return false;
    destination->assign(body.begin(), body.end());
    return true;
  }

  bool complete() const { return !header.empty() && !extension.empty(); }

  int width() const {
    return (header[0] << 4 | header[1] >> 4) |
           (((extension[1] & 1) << 1 | extension[2] >> 7) << 12);
  }

  int height() const {
    return ((header[1] & 15) << 8 | header[2]) | (((extension[2] >> 5) & 3) << 12);
  }

  bool progressive() const { return (extension[1] & 8) != 0; }

  bool operator==(const Sequence &) const = default;
};

struct Picture {
  Sequence sequence;
  unsigned coding_type = 0;
  bool closed_gop = false;
  bool top_first = false;
};

KirinoStatus read_picture(Bytes bytes, Picture &picture) {
  StartCodes codes(bytes);
  if (!codes.starts_at_zero())
    return KIRINO_INVALID_DATA;
  auto &sequence = picture.sequence;
  bool has_gop = false, has_picture_extension = false, has_slice = false, ended = false;
  uint8_t code;
  Bytes body;
  while (codes.next(code, body)) {
    if (ended)
      return KIRINO_INVALID_DATA;
    if (code == picture_start) {
      if (picture.coding_type || body.size() < 4)
        return KIRINO_INVALID_DATA;
      picture.coding_type = (body[1] >> 3) & 7;
      if (picture.coding_type < 1 || picture.coding_type > 3)
        return KIRINO_INVALID_DATA;
    } else if (code == gop_start) {
      if (has_gop || picture.coding_type || body.size() < 4)
        return KIRINO_INVALID_DATA;
      has_gop = true;
      picture.closed_gop = (body[3] & 0x60) == 0x40;
    } else if (code == extension_start && picture.coding_type) {
      if (has_picture_extension || has_slice || body.size() < 5 || (body[0] >> 4) != 8 ||
          (body[2] & 3) == 0)
        return KIRINO_INVALID_DATA;
      if ((body[2] & 3) != 3)
        return KIRINO_UNSUPPORTED;
      has_picture_extension = true;
      picture.top_first = (body[3] & 0x80) != 0;
    } else if (code >= 1 && code <= 0xaf) {
      if (!has_picture_extension || body.empty())
        return KIRINO_INVALID_DATA;
      has_slice = true;
    } else if (code == sequence_end) {
      if (!has_slice)
        return KIRINO_INVALID_DATA;
      ended = true;
    } else if (code == user_data) {
      if (has_slice)
        return KIRINO_INVALID_DATA;
    } else if (has_gop || picture.coding_type || !sequence.add(code, body)) {
      return KIRINO_INVALID_DATA;
    }
  }
  if (!codes.complete() || !has_slice ||
      (!sequence.header.empty() &&
       (!sequence.complete() || !sequence.width() || !sequence.height())))
    return KIRINO_INVALID_DATA;
  return KIRINO_OK;
}

CFHandle<CFMutableDictionaryRef> dictionary() {
  return CFHandle<CFMutableDictionaryRef>(CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}

bool set_number(CFMutableDictionaryRef target, CFStringRef key, int32_t value) {
  CFHandle<CFNumberRef> number(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value));
  if (!number)
    return false;
  CFDictionarySetValue(target, key, number.get());
  return true;
}

OSStatus make_video_format(const Sequence &config, bool top_first,
                           const KirinoVideoMetadata &metadata, CMFormatDescriptionRef *format) {
  auto extensions = dictionary();
  const int count = config.progressive() ? 1 : 2;
  if (!extensions || !set_number(extensions.get(), kCMFormatDescriptionExtension_FieldCount, count))
    return kCMFormatDescriptionError_AllocationFailed;
  if (count == 2)
    CFDictionarySetValue(extensions.get(), kCMFormatDescriptionExtension_FieldDetail,
                         top_first ? kCMFormatDescriptionFieldDetail_TemporalTopFirst
                                   : kCMFormatDescriptionFieldDetail_TemporalBottomFirst);
  if (metadata.sar_num > 0 && metadata.sar_den > 0) {
    auto aspect = dictionary();
    if (!aspect ||
        !set_number(aspect.get(), kCMFormatDescriptionKey_PixelAspectRatioHorizontalSpacing,
                    metadata.sar_num) ||
        !set_number(aspect.get(), kCMFormatDescriptionKey_PixelAspectRatioVerticalSpacing,
                    metadata.sar_den))
      return kCMFormatDescriptionError_AllocationFailed;
    CFDictionarySetValue(extensions.get(), kCMFormatDescriptionExtension_PixelAspectRatio,
                         aspect.get());
  }
  const auto set_color = [&](CFStringRef key, int code, auto string_for_code,
                             auto code_for_string) {
    if (code <= 0 || code == 2)
      return;
    const auto value = string_for_code(code);
    if (value && code_for_string(value) == code)
      CFDictionarySetValue(extensions.get(), key, value);
  };
  set_color(kCMFormatDescriptionExtension_ColorPrimaries, metadata.color_primaries,
            CVColorPrimariesGetStringForIntegerCodePoint,
            CVColorPrimariesGetIntegerCodePointForString);
  set_color(kCMFormatDescriptionExtension_TransferFunction, metadata.transfer_characteristics,
            CVTransferFunctionGetStringForIntegerCodePoint,
            CVTransferFunctionGetIntegerCodePointForString);
  set_color(kCMFormatDescriptionExtension_YCbCrMatrix, metadata.matrix_coefficients,
            CVYCbCrMatrixGetStringForIntegerCodePoint, CVYCbCrMatrixGetIntegerCodePointForString);
  if (metadata.color_range)
    CFDictionarySetValue(extensions.get(), kCMFormatDescriptionExtension_FullRangeVideo,
                         metadata.color_range == 2 ? kCFBooleanTrue : kCFBooleanFalse);
  return CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_MPEG2Video,
                                        config.width(), config.height(), extensions.get(), format);
}

bool same_id(auto a, auto b) { return a.value == b.value && a.source.value == b.source.value; }

const KirinoMediaTrackView *find_track(const KirinoMediaCatalogView &catalog, KirinoTrackID id) {
  const auto tracks = std::span(catalog.tracks, catalog.track_count);
  const auto found =
      std::ranges::find_if(tracks, [&](const auto &track) { return same_id(track.id, id); });
  return found == tracks.end() ? nullptr : &*found;
}

const KirinoMediaTrackView *resolve_ts_component(const KirinoMediaCatalogView &catalog,
                                                 const RecordingTrack &component,
                                                 KirinoMediaKind kind) {
  const KirinoMediaTrackView *replacement = nullptr;
  size_t candidates = 0;
  for (const auto &track : std::span(catalog.tracks, catalog.track_count)) {
    if (!same_id(track.service, catalog.selected_service) ||
        track.transport.kind != KIRINO_TRANSPORT_TS || track.kind != kind ||
        track.codec != component.codec ||
        (component.component_tag &&
         (!track.has_component_tag || track.component_tag != *component.component_tag)))
      continue;
    if (same_id(track.id, component.id) || track.transport.value.ts.pid == component.ts_pid)
      return &track;
    replacement = &track;
    ++candidates;
  }
  return candidates == 1 ? replacement : nullptr;
}

bool track_matches(const KirinoTrackView &track, KirinoMediaKind kind, KirinoCodec codec,
                   KirinoPayloadFormat framing, KirinoTransport transport) {
  return track.kind == kind && track.codec == codec && track.framing == framing &&
         track.transport.kind == transport && track.id.value;
}

bool supported_video(const KirinoTrackView &track, KirinoTransport transport) {
  return track_matches(track, KIRINO_MEDIA_VIDEO, KIRINO_CODEC_HEVC, KIRINO_PAYLOAD_ANNEX_B,
                       transport) ||
         (transport == KIRINO_TRANSPORT_TS &&
          (track_matches(track, KIRINO_MEDIA_VIDEO, KIRINO_CODEC_MPEG2VIDEO, KIRINO_PAYLOAD_MPEG_ES,
                         transport) ||
           track_matches(track, KIRINO_MEDIA_VIDEO, KIRINO_CODEC_H264, KIRINO_PAYLOAD_ANNEX_B,
                         transport)));
}

bool supported_audio(const KirinoTrackView &track, KirinoTransport transport) {
  return track_matches(track, KIRINO_MEDIA_AUDIO, KIRINO_CODEC_AAC_LATM,
                       KIRINO_PAYLOAD_AAC_LATM_LOAS, transport) ||
         (transport == KIRINO_TRANSPORT_TS &&
          track_matches(track, KIRINO_MEDIA_AUDIO, KIRINO_CODEC_AAC, KIRINO_PAYLOAD_AAC_ADTS,
                        transport));
}

bool mmt_service_before(const KirinoServiceView &left, const KirinoServiceView &right) {
  const auto &a = left.transport.value.mmt, &b = right.transport.value.mmt;
  if (a.context.kind != b.context.kind)
    return a.context.kind < b.context.kind;
  if (a.context.kind == KIRINO_MMT_CONTEXT_HCFB) {
    if (a.context.value.hcfb_cid != b.context.value.hcfb_cid)
      return a.context.value.hcfb_cid < b.context.value.hcfb_cid;
  } else {
    const auto flow_key = [](const KirinoMMTNetworkFlow &flow) {
      return std::tuple(flow.ip_version, std::to_array(flow.source), flow.source_port,
                        std::to_array(flow.destination), flow.destination_port);
    };
    const auto order =
        flow_key(a.context.value.ordinary_udp) <=> flow_key(b.context.value.ordinary_udp);
    if (order != 0)
      return order < 0;
  }
  return std::ranges::lexicographical_compare(Bytes(a.package_id.data, a.package_id.size),
                                              Bytes(b.package_id.data, b.package_id.size));
}

KirinoServiceID choose_service(const KirinoCatalogView &view, KirinoTransport transport,
                               const KirinoSISnapshotView *signalling) {
  const KirinoServiceView *chosen = nullptr;
  std::optional<uint16_t> chosen_number;
  for (const auto &service : std::span(view.services, view.service_count)) {
    if (service.transport.kind != transport)
      continue;
    bool video = false, audio = false;
    for (const auto &track : std::span(view.tracks, view.track_count)) {
      if (same_id(track.service, service.id)) {
        video |= supported_video(track, transport);
        audio |= supported_audio(track, transport);
      }
    }
    if (!video || !audio)
      continue;
    std::optional<uint16_t> number;
    if (transport == KIRINO_TRANSPORT_TS) {
      number = service.transport.value.ts.service_id;
    } else if (signalling) {
      for (const auto &detail :
           std::span(signalling->service_details, signalling->service_details_count)) {
        if (detail.subject.kind != KIRINO_TRANSPORT_MMT || !detail.subject.actual ||
            detail.association.state != KIRINO_SI_ASSOCIATION_BOUND ||
            !same_id(detail.association.service, service.id))
          continue;
        const auto candidate = detail.subject.value.mmt.service_id;
        if (!number || candidate < *number)
          number = candidate;
      }
    }
    if (!chosen ||
        (number != chosen_number && number && (!chosen_number || *number < *chosen_number)) ||
        (transport == KIRINO_TRANSPORT_MMT && number == chosen_number &&
         mmt_service_before(service, *chosen))) {
      chosen = &service;
      chosen_number = number;
    }
  }
  return chosen ? chosen->id : KirinoServiceID{};
}

bool valid_time(const KirinoTime &time, uint64_t epoch) {
  return time.valid && time.epoch == epoch && time.timescale > 0;
}

CMTime media_time(const KirinoTime &time) {
  return time.valid ? CMTimeMake(time.value, time.timescale) : kCMTimeInvalid;
}

struct MMTPacketTime {
  CMTime presentation, decode, duration;
};

std::optional<MMTPacketTime> mmt_packet_time(const KirinoPacket &packet) {
  const auto &sample = packet.mmt_sample;
  if (!sample || !sample->header.source_timing)
    return std::nullopt;
  const auto &timing = *sample->header.source_timing;
  if (!timing.ordinal_qualified || !timing.timescale || timing.leap_indicator ||
      timing.applied_leap_correction)
    return std::nullopt;

  // This scale represents the common 180 kHz MPU timing and 48 kHz PCM
  // periods exactly. Round the absolute NTP coordinate once, before
  // subtracting the fixed recording origin, so a seek cannot change the phase.
  constexpr int32_t scale = 720000;
  constexpr __int128 ntp_scale = __int128(1) << 32;
  const auto convert = [&](int64_t offset) -> std::optional<CMTime> {
    const auto denominator = ntp_scale * timing.timescale;
    const auto numerator =
        (__int128(timing.ntp) * timing.timescale + __int128(offset) * ntp_scale) * scale;
    auto ticks = numerator / denominator;
    const auto remainder = numerator % denominator;
    if (remainder * 2 >= denominator)
      ++ticks;
    else if (remainder * 2 <= -denominator)
      --ticks;
    if (ticks < INT64_MIN || ticks > INT64_MAX)
      return std::nullopt;
    return CMTimeMake(int64_t(ticks), scale);
  };
  const auto pts = convert(timing.pts_offset);
  const auto dts = convert(timing.dts_offset);
  if (!pts || !dts || CMTimeCompare(*pts, *dts) < 0)
    return std::nullopt;

  CMTime duration = kCMTimeInvalid;
  if (timing.declaration && timing.declaration->value.timescale == timing.timescale) {
    const auto &extended = timing.declaration->value.extended;
    const auto &offsets = extended.pts_offsets;
    // The next AU in this MPU has a declared DTS even if the recording
    // ends before its payload. The next MPU would need its own timestamp.
    if (extended.uniform_pts_offsets && offsets.size() > 1 &&
        timing.access_unit_index < offsets.size() - 1) {
      int64_t next_offset;
      if (!__builtin_add_overflow(timing.dts_offset, offsets.front(), &next_offset)) {
        const auto next = convert(next_offset);
        if (next && CMTimeCompare(*next, *dts) > 0)
          duration = CMTimeSubtract(*next, *dts);
      }
    }
  }
  return MMTPacketTime{*pts, *dts, duration};
}

KirinoStatus format_error(OSStatus status) {
  return status == kCMFormatDescriptionError_AllocationFailed ? KIRINO_NO_MEMORY
                                                              : KIRINO_INVALID_DATA;
}

WindowResult failure(KirinoStatus status) {
  return {status == KIRINO_END || status == KIRINO_AGAIN ? KIRINO_INVALID_DATA : status, {}, {}};
}
} // namespace

struct RecordingBuilder {
  std::unique_ptr<Recording> recording = std::make_unique<Recording>();
  uint64_t compressed_audio_revision = 0;
  std::array<size_t, 2> current_format{};
  const RecordingIdentity *identity = nullptr;
  std::optional<AudioConfig> audio_config;
  bool pcm_audio = false;

  struct VideoState {
    std::optional<Sequence> sequence;
    std::optional<AnnexBVideo> annex_b;
    bool top_first = false;
    std::optional<int64_t> initial_open_gop_pts;
    bool recovering = false;
  } video_state;

  using AudioDecoder = Handle<KirinoDecoder, kirino_decoder_destroy>;
  AudioDecoder audio_decoder{nullptr, kirino_decoder_destroy};
  uint64_t audio_run = 0;

  struct AdtsRestart {
    std::optional<AdtsCoreFormat> core;
    uint8_t required_flags = 0;
    unsigned ready_blocks = 0;
  } adts_restart;

  bool decode_adts = false;
  bool withheld_adts_restart = false;
  KirinoAudioLayout previous_audio_layout = KIRINO_LAYOUT_UNKNOWN;
  uint64_t previous_audio_format = 0;
  std::span<const AudioMixCheckpoint> mix_checkpoints;
  std::optional<KirinoAudioMix> inherited_mix;
  bool b32_config_verified = false;
  bool audio_mix_known = true;
  bool withheld_audio_mix = false;
  bool audio_preroll = false;
  bool previous_pcm_time_proven = false;
  bool canonical_mmt_time = false;
  bool positioned = false;

  struct VideoOrdinal {
    uint32_t mpu;
    uint64_t index;
  };

  std::optional<VideoOrdinal> initial_video_ordinal;

  struct AudioReceipt {
    KirinoSourcePosition source{};
    KirinoTime pts{};
    CMTime canonical = kCMTimeInvalid;
    uint64_t end = 0;
    bool b32_config_verified = false;
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest{};
    std::optional<AdtsCoreFormat> adts_core;
  };

  std::array<AudioReceipt, 64> audio_receipts;
  size_t next_audio_receipt = 0;

  struct PendingAudio {
    uint64_t run = 0;
    AudioDecoder decoder{nullptr, kirino_decoder_destroy};
    std::array<AudioReceipt, 64> receipts{};
    size_t next_receipt = 0;
    AdtsRestart restart;
  };

  std::optional<PendingAudio> pending_audio;
  size_t selected_aus = 0, source_blocks = 0, payload_bytes = 0;

  KirinoStatus add_format(Track &track, CMFormatDescriptionRef format, size_t &index) {
    auto &formats = track.formats_;
    const auto existing = std::ranges::find_if(formats, [&](const auto &candidate) {
      return CMFormatDescriptionEqual(candidate.get(), format);
    });
    index = size_t(existing - formats.begin());
    if (existing != formats.end())
      return KIRINO_OK;
    if (formats.size() == max_formats)
      return KIRINO_LIMIT;
    formats.push_back(Track::Format(static_cast<CMFormatDescriptionRef>(CFRetain(format))));
    return KIRINO_OK;
  }

  void append_block(Track &track, Sample sample, bool from_source = true) {
    payload_bytes += sample.payload_.size();
    sample.first_index_ = track.sample_count_;
    track.sample_count_ += sample.count_;
    track.samples_.push_back(std::move(sample));
    source_blocks += from_source;
  }

  KirinoStatus settle_pcm_block(Track &track, CMTime next) {
    if (track.samples_.empty())
      return KIRINO_OK;
    auto &previous = track.samples_.back();
    const auto last = CMTimeAdd(previous.presentation, CMTimeMake(int64_t(previous.count_) - 1,
                                                                  previous.duration.timescale));
    if (CMTimeCompare(last, next) < 0)
      return KIRINO_OK;
    const auto earlier = CMTimeSubtract(last, CMTimeMake(1, previous.duration.timescale));
    if (previous.count_ <= 1 || CMTimeCompare(earlier, next) >= 0)
      return KIRINO_INVALID_DATA;
    // The next AAC timestamp can move into the final PCM frame by a fraction
    // of a sample period. Keep the next block's original timestamp.
    const auto stride = previous.payload_.size() / previous.count_;
    previous.payload_.resize(previous.payload_.size() - stride);
    --previous.count_;
    --previous.duration.value;
    --track.sample_count_;
    payload_bytes -= stride;
    return KIRINO_OK;
  }

  KirinoStatus append_pid_switch_silence(Track &track, const Sample &next) {
    if (!previous_pcm_time_proven || track.samples_.empty())
      return KIRINO_OK;
    const auto &previous = track.samples_.back();
    const auto start = CMTimeAdd(previous.presentation, previous.duration);
    const auto gap = CMTimeSubtract(next.presentation, start);
    // Keep a short, observed switch gap in the PCM timeline. AVPlayer's
    // audio queue can otherwise concatenate the samples across the gap.
    // Longer intervals stay sparse so local replay need not span them.
    if (!CMTIME_IS_NUMERIC(gap) || CMTIME_HAS_BEEN_ROUNDED(gap) ||
        CMTimeCompare(gap, kCMTimeZero) <= 0 || CMTimeCompare(gap, CMTimeMake(1, 4)) > 0)
      return KIRINO_OK;
    const auto frames =
        CMTimeConvertScale(gap, previous.duration.timescale, kCMTimeRoundingMethod_RoundTowardZero)
            .value;
    if (!frames)
      return KIRINO_OK;
    const auto stride = previous.payload_.size() / previous.count_;
    if (uint64_t(frames) > (max_bytes - payload_bytes - next.payload_.size()) / stride)
      return KIRINO_LIMIT;
    Sample silence{};
    silence.presentation = silence.decode = start;
    silence.duration = CMTimeMake(frames, previous.duration.timescale);
    silence.count_ = size_t(frames);
    silence.format_index_ = previous.format_index_;
    // Replay begins from the preceding AU. The cursor hashes the silence
    // itself because these frames have no encoded payload in the source.
    silence.source_offset = previous.source_offset;
    silence.random_access = true;
    silence.payload_.resize(silence.count_ * stride);
    // At most one generated block per replacement source block. Charge its
    // storage without consuming an access-unit slot from the acquisition.
    append_block(track, std::move(silence), false);
    return KIRINO_OK;
  }

  void forget_inherited_mix() {
    if (inherited_mix) {
      inherited_mix.reset();
      audio_mix_known = false;
    }
  }

  KirinoStatus check_adts_restart(const KirinoFrame &frame,
                                  const std::optional<AdtsCoreFormat> &core, AdtsRestart &restart,
                                  bool preroll) {
    const auto *state = av_frame_get_side_data(frame.native, AV_FRAME_DATA_AAC_RESTART_STATE);
    if (!state || state->size != 2 || state->data[0] != 1)
      return KIRINO_UNSUPPORTED;
    if (core && core != restart.core) {
      restart.core = core;
      restart.ready_blocks = 0;
      restart.required_flags =
          identity && identity->adts_restart && identity->adts_restart->core == *core
              ? identity->adts_restart->required_flags
              : 0;
    }
    const auto flags = state->data[1];
    uint8_t observed = 0;
    if (flags & AV_AAC_RESTART_EXPECT_SBR)
      observed |= AV_AAC_RESTART_SBR_READY;
    if (flags & AV_AAC_RESTART_PS_PRESENT)
      observed |= AV_AAC_RESTART_PS_READY;
    if (observed & ~restart.required_flags) {
      restart.required_flags |= observed;
      restart.ready_blocks = 0;
    }
    if (!preroll || !restart.required_flags)
      return KIRINO_OK;
    // A fresh decoder needs initialized parameters and filterbank history.
    if ((flags & restart.required_flags) != restart.required_flags)
      restart.ready_blocks = 0;
    else if (restart.ready_blocks == 2)
      return KIRINO_OK;
    else
      ++restart.ready_blocks;
    return KIRINO_AGAIN;
  }

  static bool matches_audio_receipt(const AudioReceipt &receipt, const KirinoFrameView &view) {
    return receipt.pts.valid && view.source_pts.valid &&
           receipt.source.physical_offset == view.source_position.physical_offset &&
           receipt.source.observation.source.value ==
               view.source_position.observation.source.value &&
           receipt.source.observation.acquisition_epoch ==
               view.source_position.observation.acquisition_epoch &&
           receipt.pts.epoch == view.source_pts.epoch &&
           CMTimeCompare(media_time(receipt.pts), media_time(view.source_pts)) == 0;
  }

  KirinoStatus append_pcm(const KirinoFrame &frame, uint64_t epoch, bool pid_changed = false) {
    const auto &view = *kirino_frame_view(&frame);
    if (!valid_time(view.pts, epoch) || view.sample_count <= 0 || view.sample_rate <= 0 ||
        view.channels <= 0)
      return KIRINO_INVALID_DATA;
    const auto preroll = std::exchange(audio_preroll, false);
    auto &track = recording->tracks_[static_cast<size_t>(TrackKind::audio)];
    const auto count = size_t(view.sample_count);
    Sample sample;
    sample.count_ = count;
    sample.presentation = sample.decode = media_time(view.pts);
    sample.duration = CMTimeMake(view.sample_count, view.sample_rate);
    sample.source_offset = view.source_position.physical_offset;
    const auto matches_receipt = [&](const AudioReceipt &candidate) {
      return matches_audio_receipt(candidate, view);
    };
    const auto receipt = std::ranges::find_if(audio_receipts, matches_receipt);
    if (decode_adts) {
      const auto status = check_adts_restart(
          frame, receipt != audio_receipts.end() ? receipt->adts_core : std::nullopt, adts_restart,
          positioned);
      if (status == KIRINO_AGAIN) {
        if (!track.samples_.empty())
          return KIRINO_UNSUPPORTED;
        withheld_adts_restart = true;
        return KIRINO_OK;
      }
      if (status != KIRINO_OK)
        return status;
    }
    if (receipt != audio_receipts.end())
      sample.source_audio_digest = receipt->digest;
    const bool surround = view.audio_layout == KIRINO_LAYOUT_22_2;
    std::optional<AudioMixKey> mix_key;
    if (canonical_mmt_time) {
      if (view.pts_estimated || receipt == audio_receipts.end())
        return KIRINO_INVALID_DATA;
      const auto phase = CMTimeSubtract(media_time(view.pts), media_time(view.source_pts));
      const auto canonical = CMTimeAdd(receipt->canonical, phase);
      if (!CMTIME_IS_NUMERIC(canonical) || CMTIME_HAS_BEEN_ROUNDED(canonical))
        return KIRINO_INVALID_DATA;
      sample.presentation = sample.decode = canonical;
      sample.source_end = receipt->end;
      if (surround && view.channels == 24 && view.channel_order && receipt->b32_config_verified &&
          sample.source_offset >= 0 && sample.source_end > uint64_t(sample.source_offset) &&
          std::none_of(std::next(receipt), audio_receipts.end(), matches_receipt)) {
        mix_key = AudioMixKey{sample.source_offset,
                              sample.source_end,
                              receipt->digest,
                              receipt->canonical,
                              canonical,
                              view.sample_rate,
                              view.sample_count,
                              view.sample_format,
                              view.planar,
                              {}};
        std::copy_n(view.channel_order, mix_key->channel_order.size(),
                    mix_key->channel_order.begin());
      }
    }
    if (inherited_mix && (!mix_key || previous_audio_format != view.format_id))
      forget_inherited_mix();
    const bool layout_changed = previous_audio_layout != KIRINO_LAYOUT_UNKNOWN &&
                                previous_audio_layout != view.audio_layout;
    previous_audio_layout = view.audio_layout;
    previous_audio_format = view.format_id;
    KirinoAudioMix decoded_mix{};
    if (surround) {
      if (const auto status = kirino_frame_audio_mix(&frame, &decoded_mix); status != KIRINO_OK)
        return status;
      if (decoded_mix.surround_origin == KIRINO_MIX_SIGNALLED) {
        inherited_mix.reset();
        audio_mix_known = true;
      }
    }
    audio_mix_known = audio_mix_known || !surround || layout_changed;
    if (!audio_mix_known && mix_key) {
      const auto previous = std::ranges::find(mix_checkpoints, *mix_key, &AudioMixCheckpoint::key);
      if (previous != mix_checkpoints.end()) {
        inherited_mix = previous->mix;
        audio_mix_known = true;
      }
    }
    if (!audio_mix_known) {
      // A checkpoint proves the mix from its frame onward. Earlier frames
      // remain unpublished, and a loss after publication fails this window.
      if (!track.samples_.empty())
        return KIRINO_UNSUPPORTED;
      withheld_audio_mix = true;
      return KIRINO_OK;
    }
    if (inherited_mix)
      inherited_mix->surround_unapplied |= decoded_mix.surround_unapplied;
    const size_t stride = std::min(view.channels, 6) * sizeof(float);
    if (source_blocks == max_samples || count > (max_bytes - payload_bytes) / stride)
      return KIRINO_LIMIT;
    CMSampleBufferRef raw_sample = nullptr;
    const auto status = kirino::apple::copy_audio_sample(&frame, KIRINO_APPLE_AUDIO_SURROUND,
                                                         inherited_mix ? &*inherited_mix : nullptr,
                                                         &raw_sample, nullptr);
    CFHandle<CMSampleBufferRef> pcm(raw_sample);
    if (status != KIRINO_OK)
      return status;
    const auto format = CMSampleBufferGetFormatDescription(pcm.get());
    const auto data = CMSampleBufferGetDataBuffer(pcm.get());
    const auto size = count * stride;
    if (CMSampleBufferGetNumSamples(pcm.get()) != view.sample_count ||
        CMSampleBufferGetTotalSampleSize(pcm.get()) != size || !format || !data)
      return KIRINO_INVALID_DATA;
    track.pcm_ = true;
    if (const auto added = add_format(track, format, sample.format_index_); added != KIRINO_OK)
      return added;
    sample.random_access = true;
    sample.depends_on_others = sample.is_depended_on_by_others = false;
    sample.decode_preroll = preroll;
    sample.payload_.resize(size);
    if (CMBlockBufferCopyDataBytes(data, 0, size, sample.payload_.data()) != noErr)
      return KIRINO_IO_ERROR;
    if (const auto status = settle_pcm_block(track, sample.presentation); status != KIRINO_OK)
      return status;
    const bool time_proven =
        !view.pts_estimated && receipt != audio_receipts.end() && sample.source_offset >= 0;
    if (pid_changed && time_proven) {
      if (const auto status = append_pid_switch_silence(track, sample); status != KIRINO_OK)
        return status;
    }
    append_block(track, std::move(sample));
    previous_pcm_time_proven = time_proven;
    if (mix_key)
      recording->mix_checkpoints_.push_back({*mix_key, inherited_mix.value_or(decoded_mix)});
    return KIRINO_OK;
  }

  KirinoStatus receive_audio(uint64_t epoch, bool &progress) {
    for (;;) {
      KirinoFrame *raw = nullptr;
      const auto status = kirino_decoder_receive(audio_decoder.get(), &raw);
      Handle<KirinoFrame, kirino_frame_release> frame(raw, kirino_frame_release);
      if (status != KIRINO_OK)
        return status;
      progress = true;
      if (const auto appended = append_pcm(*frame, epoch); appended != KIRINO_OK)
        return appended;
    }
  }

  KirinoStatus drain_audio(uint64_t epoch) {
    if (!audio_decoder)
      return KIRINO_OK;
    auto status = kirino_decoder_drain(audio_decoder.get());
    if (status == KIRINO_AGAIN) {
      bool progress = false;
      status = receive_audio(epoch, progress);
      if (status != KIRINO_AGAIN || !progress)
        return status == KIRINO_END ? KIRINO_OK : status;
      status = kirino_decoder_drain(audio_decoder.get());
    }
    if (status != KIRINO_OK)
      return status;
    bool progress = false;
    status = receive_audio(epoch, progress);
    return status == KIRINO_END ? KIRINO_OK : status;
  }

  static KirinoStatus open_audio_decoder(const KirinoDemuxRunView &run, AudioDecoder &decoder) {
    KirinoDecodeConfig config{};
    config.epoch = run.epoch;
    config.aac_selection = KIRINO_AAC_MAIN;
    KirinoDecoder *raw = nullptr;
    const auto status = kirino_decoder_create(&run.track, &config, &raw, nullptr);
    decoder.reset(raw);
    return status;
  }

  void adopt_audio_decoder(AudioDecoder decoder, const KirinoDemuxRunView &run) {
    audio_decoder = std::move(decoder);
    audio_preroll = positioned && !audio_run;
    audio_run = run.run_id;
    decode_adts = run.track.framing == KIRINO_PAYLOAD_AAC_ADTS;
    adts_restart = {};
    previous_audio_format = 0;
    inherited_mix.reset();
    b32_config_verified = false;
    audio_mix_known = !positioned;
    audio_receipts = {};
    next_audio_receipt = 0;
  }

  AudioReceipt make_audio_receipt(const KirinoPacket &packet, CMTime presentation,
                                  bool adts) const {
    const auto &view = *kirino_packet_view(&packet);
    AudioReceipt receipt{packet.source_position(),
                         view.pts,
                         presentation,
                         view.has_input_range ? view.input_end : 0,
                         b32_config_verified,
                         {},
                         {}};
    if (adts) {
      const auto bytes = Bytes(view.payload, view.payload_size);
      if (const auto header = demux::inspect_adts(bytes); header && header->size == bytes.size())
        receipt.adts_core = AdtsCoreFormat{header->sample_rate, header->channel_config,
                                           uint8_t(bytes[2] >> 6), bool(bytes[1] & 8)};
    }
    CC_SHA256(view.payload, CC_LONG(view.payload_size), receipt.digest.data());
    return receipt;
  }

  KirinoStatus decode_replacement_audio(const KirinoPacket &packet, const KirinoDemuxRunView &run,
                                        CMTime presentation, bool pid_changed) {
    if (!pending_audio || pending_audio->run != run.run_id) {
      pending_audio.emplace();
      pending_audio->run = run.run_id;
      if (const auto status = open_audio_decoder(run, pending_audio->decoder); status != KIRINO_OK)
        return status;
    }
    auto &pending = *pending_audio;
    const bool adts = run.track.framing == KIRINO_PAYLOAD_AAC_ADTS;
    if (const auto status = kirino_decoder_send(pending.decoder.get(), &packet);
        status != KIRINO_OK)
      return status;
    pending.receipts[pending.next_receipt] = make_audio_receipt(packet, presentation, adts);
    pending.next_receipt = (pending.next_receipt + 1) % pending.receipts.size();
    for (;;) {
      KirinoFrame *raw = nullptr;
      const auto status = kirino_decoder_receive(pending.decoder.get(), &raw);
      Handle<KirinoFrame, kirino_frame_release> frame(raw, kirino_frame_release);
      if (status == KIRINO_AGAIN)
        return KIRINO_OK;
      if (status != KIRINO_OK)
        return status;
      if (adts) {
        const auto &view = *kirino_frame_view(frame.get());
        const auto receipt = std::ranges::find_if(pending.receipts, [&](const auto &value) {
          return matches_audio_receipt(value, view);
        });
        const auto core = receipt != pending.receipts.end() ? receipt->adts_core : std::nullopt;
        const auto ready = check_adts_restart(*frame, core, pending.restart, true);
        if (ready == KIRINO_AGAIN)
          continue;
        if (ready != KIRINO_OK)
          return ready;
      }
      if (const auto drained = drain_audio(run.epoch); drained != KIRINO_OK)
        return drained;
      adopt_audio_decoder(std::move(pending.decoder), run);
      adts_restart = pending.restart;
      audio_receipts = std::move(pending.receipts);
      next_audio_receipt = pending.next_receipt;
      pending_audio.reset();
      if (const auto appended = append_pcm(*frame, run.epoch, pid_changed); appended != KIRINO_OK)
        return appended;
      bool progress = false;
      const auto received = receive_audio(run.epoch, progress);
      return received == KIRINO_AGAIN ? KIRINO_OK : received;
    }
  }

  enum class AudioTransition { unchanged, restarted_component, changed_pid };

  KirinoStatus decode_audio(const KirinoPacket &packet, const KirinoDemuxRunView &run,
                            CMTime presentation, AudioTransition transition) {
    if (transition != AudioTransition::unchanged && run.run_id != audio_run)
      return decode_replacement_audio(packet, run, presentation,
                                      transition == AudioTransition::changed_pid);
    if (run.run_id != audio_run) {
      if (const auto status = drain_audio(run.epoch); status != KIRINO_OK)
        return status;
      AudioDecoder decoder(nullptr, kirino_decoder_destroy);
      if (const auto status = open_audio_decoder(run, decoder); status != KIRINO_OK)
        return status;
      adopt_audio_decoder(std::move(decoder), run);
    }
    auto status = kirino_decoder_send(audio_decoder.get(), &packet);
    if (status == KIRINO_AGAIN) {
      bool progress = false;
      status = receive_audio(run.epoch, progress);
      if (status != KIRINO_AGAIN || !progress)
        return status;
      status = kirino_decoder_send(audio_decoder.get(), &packet);
    }
    if (status != KIRINO_OK)
      return status;
    const auto &view = *kirino_packet_view(&packet);
    if (canonical_mmt_time && (!view.has_input_range || view.physical_offset < 0))
      return KIRINO_INVALID_DATA;
    if (canonical_mmt_time) {
      const Bytes loas(view.payload, view.payload_size);
      if (loas.size() < 4 || loas[0] != 0x56 || (loas[1] & 0xe0) != 0xe0) {
        b32_config_verified = false;
      } else if (!(loas[3] & 0x80)) {
        const auto header = mmt::inspect_latm_header(loas);
        b32_config_verified = header.reason == mmt::LATMHeaderReason::acquired_crc_unverified &&
                              header.header.channel_configuration == 13;
      }
    }
    audio_receipts[next_audio_receipt] = make_audio_receipt(packet, presentation, decode_adts);
    next_audio_receipt = (next_audio_receipt + 1) % audio_receipts.size();
    bool progress = false;
    status = receive_audio(run.epoch, progress);
    return status == KIRINO_AGAIN ? KIRINO_OK : status;
  }

  void observe_video_start(Track &track, const KirinoPacket &packet, CMTime decode) {
    if (!positioned || !canonical_mmt_time ||
        (!track.samples_.empty() && CMTimeCompare(decode, track.samples_.front().presentation) > 0))
      return;
    const auto &header = packet.mmt_sample->header;
    if (!header.mpu_sequence_number || !header.source_timing)
      return;
    const VideoOrdinal next{*header.mpu_sequence_number, header.source_timing->access_unit_index};
    // The MMT parser may withhold RASL pictures at the first CRA of a
    // replay. Earlier windows still contain those positions.
    if (initial_video_ordinal && initial_video_ordinal->mpu == next.mpu &&
        next.index > initial_video_ordinal->index && next.index - initial_video_ordinal->index > 1)
      track.first_contiguous_decode_index_ = track.sample_count_;
    initial_video_ordinal = next;
  }

  KirinoStatus append(const KirinoPacket &packet, const KirinoCatalogView &catalog,
                      const KirinoTrackView &selected, TrackKind kind,
                      const KirinoVideoMetadata &metadata,
                      AudioTransition transition = AudioTransition::unchanged) {
    const auto &view = *kirino_packet_view(&packet);
    const auto *run = kirino_packet_run(&packet);
    const auto i = static_cast<size_t>(kind);
    auto &track = recording->tracks_[i];
    const bool video = kind == TrackKind::video;
    const bool latm = selected.codec == KIRINO_CODEC_AAC_LATM;
    const bool mmt = selected.transport.kind == KIRINO_TRANSPORT_MMT;
    if (!run || !run->run_id || !view.configuration_revision || run->epoch != catalog.epoch ||
        !same_id(run->track.id, selected.id) || !same_id(view.service, catalog.selected_service) ||
        view.codec != selected.codec || run->track.framing != selected.framing ||
        (!mmt && (run->track.time_base_num != selected.time_base_num ||
                  run->track.time_base_den != selected.time_base_den)) ||
        (!video && !pcm_audio && compressed_audio_revision &&
         view.configuration_revision != compressed_audio_revision))
      return KIRINO_UNSUPPORTED;
    if (view.epoch != catalog.epoch)
      return KIRINO_INVALID_DATA;
    if (selected_aus == max_samples)
      return KIRINO_LIMIT;
    ++selected_aus;

    if (video && !video_state.annex_b && view.codec != KIRINO_CODEC_MPEG2VIDEO)
      video_state.annex_b.emplace(view.codec);
    const bool timed =
        valid_time(view.pts, view.epoch) && (latm || valid_time(view.dts, view.epoch));
    if (video && (view.corrupt || (view.discontinuity && packet.mmt_sample &&
                                   packet.mmt_sample->header.discontinuity_reason ==
                                       mmt::DiscontinuityReason::continuity_loss)))
      video_state.recovering = true;
    const bool resuming_video = video && video_state.recovering;
    if (resuming_video && (view.corrupt || !timed || !view.random_access))
      return KIRINO_OK;
    // A byte seek can deliver MPEG-2 pictures before it sees a sequence
    // header. Those pictures have no established duration or decoder state.
    if (positioned && video && view.codec == KIRINO_CODEC_MPEG2VIDEO && track.samples_.empty() &&
        !view.random_access)
      return KIRINO_OK;
    if (view.corrupt || (view.discontinuity && !track.samples_.empty() && !resuming_video) ||
        !timed || !view.payload || !view.payload_size)
      return KIRINO_INVALID_DATA;
    auto presentation = media_time(view.pts);
    auto decode = media_time(view.dts);
    auto duration = media_time(view.duration);
    if (canonical_mmt_time) {
      const auto timing = mmt_packet_time(packet);
      if (!timing)
        return KIRINO_INVALID_DATA;
      presentation = timing->presentation;
      decode = timing->decode;
      if (!CMTIME_IS_NUMERIC(duration))
        duration = timing->duration;
    }
    if (!video && pcm_audio)
      return decode_audio(packet, *run, presentation, transition);
    if ((!view.duration.valid && !mmt) ||
        (view.duration.valid &&
         (!valid_time(view.duration, view.epoch) || view.duration.value <= 0)) ||
        (!track.samples_.empty() && CMTimeCompare(track.samples_.back().decode, decode) > 0))
      return KIRINO_INVALID_DATA;
    if (source_blocks == max_samples || view.payload_size > max_bytes - payload_bytes)
      return KIRINO_LIMIT;

    if (mmt && !track.samples_.empty() && !resuming_video) {
      auto &previous = track.samples_.back();
      // A leading picture still gives a DTS boundary. Across a loss, the first
      // recovered DTS may be separated by several withheld pictures.
      if (!CMTIME_IS_NUMERIC(previous.duration) && previous.decode.timescale == decode.timescale) {
        int64_t ticks;
        if (__builtin_sub_overflow(decode.value, previous.decode.value, &ticks))
          return KIRINO_INVALID_DATA;
        if (ticks > 0)
          previous.duration = CMTimeMake(ticks, decode.timescale);
      }
    }

    const Bytes run_config(run->track.codec_config, run->track.codec_config_size);
    Bytes bytes(view.payload, view.payload_size);
    Sample sample;
    CMFormatDescriptionRef format = nullptr;
    const bool first_video_replayed = video && track.samples_.empty() && identity &&
                                      view.physical_offset >= 0 &&
                                      view.physical_offset == identity->first_video_offset &&
                                      CMTimeCompare(decode, identity->first_video_decode) == 0;
    const bool retain_starting_leading = positioned && !first_video_replayed;
    if (video && video_state.annex_b) {
      const auto status = video_state.annex_b->convert(
          run_config, bytes, presentation.value, max_bytes - payload_bytes, sample, sample.payload_,
          &format, retain_starting_leading, resuming_video);
      if (status != KIRINO_OK || sample.payload_.empty())
        return status;
    } else if (video) {
      Picture picture;
      if (const auto status = read_picture(bytes, picture); status != KIRINO_OK)
        return status;
      sample.depends_on_others = picture.coding_type != 1;
      sample.is_depended_on_by_others = picture.coding_type != 3;
      const bool has_sequence = picture.sequence.complete();
      const bool access_point = view.random_access && !sample.depends_on_others && has_sequence;
      const bool first_picture = track.formats_.empty();
      auto &sequence = video_state.sequence;
      auto &top_first = video_state.top_first;
      auto &initial_open_gop_pts = video_state.initial_open_gop_pts;
      const bool sequence_changed = has_sequence && (!sequence || *sequence != picture.sequence);
      if ((first_picture || resuming_video) && !access_point)
        return KIRINO_OK;
      if (sequence_changed && !access_point)
        return KIRINO_UNSUPPORTED;
      if (initial_open_gop_pts && picture.coding_type == 3 &&
          view.pts.value < *initial_open_gop_pts)
        return KIRINO_OK;
      const bool suppress_leading =
          resuming_video || (first_picture ? !retain_starting_leading : sequence_changed);
      sample.random_access = access_point && (picture.closed_gop || suppress_leading);
      sample.partial_sync = access_point && !sample.random_access;
      if (suppress_leading && !picture.closed_gop)
        initial_open_gop_pts = view.pts.value;
      else if (access_point)
        initial_open_gop_pts.reset();
      if (sequence_changed)
        sequence = std::move(picture.sequence);
      const bool field_changed = !sequence->progressive() && top_first != picture.top_first;
      if (first_picture || sequence_changed || field_changed) {
        top_first = picture.top_first;
        const auto status = make_video_format(*sequence, top_first, metadata, &format);
        if (status != noErr)
          return format_error(status);
      }
    } else {
      AudioUnit unit;
      if (const auto status = read_adts(bytes, unit); status != KIRINO_OK)
        return status;
      if ((audio_config && unit.config != *audio_config) ||
          (!run_config.empty() && !std::ranges::equal(run_config, unit.config.specific_config())))
        return KIRINO_UNSUPPORTED;
      bytes = unit.payload;
      sample.random_access = true;
      sample.depends_on_others = sample.is_depended_on_by_others = false;
      if (track.formats_.empty()) {
        audio_config = unit.config;
        const auto status = audio_config->make_format(&format);
        if (status != noErr)
          return format_error(status);
      }
    }
    if (CFHandle<CMFormatDescriptionRef> owner{format}; owner) {
      if (const auto added = add_format(track, format, current_format[i]); added != KIRINO_OK)
        return added;
    }
    sample.format_index_ = current_format[i];
    sample.presentation = presentation;
    sample.decode = decode;
    sample.duration = duration;
    sample.source_offset = view.physical_offset;
    sample.source_end = view.has_input_range ? view.input_end : 0;
    if (sample.payload_.empty())
      sample.payload_.assign(bytes.begin(), bytes.end());
    if (video)
      observe_video_start(track, packet, decode);
    append_block(track, std::move(sample));
    if (video)
      video_state.recovering = false;
    else
      compressed_audio_revision = view.configuration_revision;
    return KIRINO_OK;
  }

  bool pcm_target_ready(const Track &audio, const WindowTarget &target, CMTime origin,
                        CMTime edge) const {
    const auto blocks = audio.samples();
    if (target.pcm_frames) {
      const auto &goal = *target.pcm_frames;
      const auto decode = CMTimeAdd(origin, goal.block_decode);
      const auto block = std::ranges::find_if(blocks, [&](const Sample &sample) {
        return sample.source_offset == goal.block_offset &&
               CMTimeCompare(sample.decode, decode) == 0;
      });
      if (block == blocks.end() || goal.frame_offset >= block->sample_count())
        return false;
      // The last block still needs a successor to settle overlapping timestamps.
      const auto settled = blocks.back().first_index();
      const auto frame = block->first_index() + goal.frame_offset;
      return frame < settled && goal.advance < settled - frame;
    }
    const auto through = CMTimeAdd(origin, target.pcm_through);
    if (!CMTIME_IS_NUMERIC(through) || CMTimeCompare(through, blocks.back().decode) >= 0)
      return false;
    return CMTimeCompare(through, edge) <= 0 ||
           (blocks.size() > 1 && CMTimeCompare(edge, blocks[blocks.size() - 2].decode) < 0);
  }

  bool window_ready(size_t read_bytes, bool positioned_by_byte,
                    const std::optional<WindowTarget> &target, CMTime origin) const {
    const auto &video = recording->track(TrackKind::video);
    const auto &audio = recording->track(TrackKind::audio);
    if (video_state.recovering || audio.samples_.empty() || video.samples_.size() < 4)
      return false;
    const bool continue_video =
        target && (target->include_next_video_sample || target->stop_at_video_target);
    const auto sample_target =
        positioned_by_byte || continue_video ? max_samples - 1 : window_samples;
    const auto head_byte_target = canonical_mmt_time && !identity ? mmt_head_bytes : window_bytes;
    const auto byte_target = positioned_by_byte ? byte_window_bytes : head_byte_target;
    const bool extend_audio = target && target->track == TrackKind::audio &&
                              adts_restart.required_flags && !positioned_by_byte;
    const bool pcm_span = target && CMTIME_IS_NUMERIC(target->pcm_through);
    if (target && CMTIME_IS_NUMERIC(origin) &&
        (positioned_by_byte || continue_video || extend_audio || pcm_span)) {
      const auto &first = recording->track(target->track).samples_.front();
      const auto time = target->presentation ? first.presentation : first.decode;
      const auto absolute = CMTimeAdd(origin, target->time);
      if (CMTIME_IS_NUMERIC(absolute)) {
        if (CMTimeCompare(absolute, time) < 0)
          return true;
        if (target->stop_at_pcm_target && (target->pcm_frames || pcm_span))
          return pcm_target_ready(audio, *target, origin, absolute) ||
                 selected_aus >= sample_target || read_bytes >= pcm_window_bytes;
        if (pcm_span) {
          // A later block settles the requested last frame if PCM times overlap.
          const auto through = CMTimeAdd(origin, target->pcm_through);
          if (CMTIME_IS_NUMERIC(through) &&
              CMTimeCompare(through, audio.samples_.back().decode) >= 0)
            return selected_aus >= max_samples - 1 || read_bytes >= byte_window_bytes;
        }
        const auto lookahead = CMTimeAdd(absolute, CMTimeMake(1, 2));
        if (extend_audio && CMTimeCompare(lookahead, audio.samples_.back().presentation) >= 0)
          return selected_aus >= max_samples - 1;
        if (continue_video && selected_aus < sample_target &&
            (target->stop_at_video_target || read_bytes >= byte_target)) {
          const auto right = video.samples_.back().decode;
          // A high-bitrate GOP can fill the byte window before the next
          // access point. Keep it in one read while the caller has room.
          if (read_bytes < target->gop_read_limit &&
              std::ranges::none_of(
                  video.samples_,
                  [&](const Sample &sample) {
                    return (sample.random_access || sample.partial_sync) &&
                           CMTimeCompare(sample.decode, absolute) > 0;
                  }))
            return false;
          if (!target->presentation)
            return CMTimeCompare(absolute, right) < 0;
          // A future decoded sample can still precede any PTS at or after this DTS.
          return std::ranges::any_of(video.samples_, [&](const Sample &sample) {
            return CMTimeCompare(absolute, sample.presentation) < 0 &&
                   CMTimeCompare(sample.presentation, right) < 0;
          });
        }
      }
    }
    return selected_aus >= sample_target || read_bytes >= byte_target;
  }

  WindowResult finish(uint64_t epoch, CMTime origin, bool confirmed_end, CMTime &original_time) {
    if (const auto status = drain_audio(epoch); status != KIRINO_OK)
      return failure(status);
    if ((withheld_audio_mix || withheld_adts_restart) &&
        recording->track(TrackKind::audio).samples().empty())
      return failure(KIRINO_UNSUPPORTED);
    int32_t timescale = CMTIME_IS_NUMERIC(origin) ? origin.timescale : 1;
    for (const auto &track : recording->tracks_) {
      if (track.samples_.empty())
        return failure(KIRINO_INVALID_DATA);
      for (const auto &sample : track.samples_) {
        for (const auto time : {sample.presentation, sample.decode, sample.duration}) {
          if (!CMTIME_IS_NUMERIC(time))
            continue;
          const auto common = std::lcm<int64_t>(timescale, time.timescale);
          if (common > std::numeric_limits<int32_t>::max())
            return failure(KIRINO_UNSUPPORTED);
          timescale = int32_t(common);
        }
      }
    }
    int64_t origin_ticks = std::numeric_limits<int64_t>::max();
    if (CMTIME_IS_NUMERIC(origin) &&
        __builtin_mul_overflow(origin.value, timescale / origin.timescale, &origin_ticks))
      return failure(KIRINO_INVALID_DATA);
    for (auto &track : recording->tracks_) {
      for (auto &sample : track.samples_) {
        for (auto *time : {&sample.presentation, &sample.decode, &sample.duration}) {
          if (!CMTIME_IS_NUMERIC(*time))
            continue;
          if (__builtin_mul_overflow(time->value, timescale / time->timescale, &time->value))
            return failure(KIRINO_INVALID_DATA);
          time->timescale = timescale;
        }
        if (!CMTIME_IS_NUMERIC(origin))
          origin_ticks = std::min(origin_ticks, sample.presentation.value);
      }
    }
    int64_t end = 0;
    bool complete_duration = true;
    for (auto &track : recording->tracks_) {
      std::optional<int64_t> previous_frame_pts;
      for (auto &sample : track.samples_) {
        if (__builtin_sub_overflow(sample.presentation.value, origin_ticks,
                                   &sample.presentation.value) ||
            __builtin_sub_overflow(sample.decode.value, origin_ticks, &sample.decode.value))
          return failure(KIRINO_INVALID_DATA);
        // The wire value carries no NTP era. A displacement that could cross
        // half an era cannot be mapped to this recording origin.
        const int64_t era_half = (int64_t(1) << 31) * timescale;
        if (canonical_mmt_time &&
            (sample.presentation.value <= -era_half || sample.presentation.value >= era_half ||
             sample.decode.value <= -era_half || sample.decode.value >= era_half))
          return failure(KIRINO_INVALID_DATA);
        if (!CMTIME_IS_NUMERIC(sample.duration))
          continue;
        int64_t sample_end;
        if (__builtin_add_overflow(sample.presentation.value, sample.duration.value, &sample_end))
          return failure(KIRINO_INVALID_DATA);
        end = std::max(end, sample_end);
        if (track.pcm_) {
          if (previous_frame_pts && *previous_frame_pts >= sample.presentation.value)
            return failure(KIRINO_INVALID_DATA);
          previous_frame_pts = sample_end - sample.duration.value / int64_t(sample.count_);
        }
      }
      if (track.pcm_) {
        complete_duration &= CMTIME_IS_NUMERIC(track.samples_.back().duration);
        continue;
      }
      auto &order = track.presentation_order_;
      order.resize(track.samples_.size());
      std::iota(order.begin(), order.end(), size_t(0));
      const auto presentation = [&](size_t index) {
        return track.samples_[index].presentation.value;
      };
      std::sort(order.begin(), order.end(),
                [&](size_t a, size_t b) { return presentation(a) < presentation(b); });
      if (std::adjacent_find(order.begin(), order.end(), [&](size_t a, size_t b) {
            return presentation(a) == presentation(b);
          }) != order.end())
        return failure(KIRINO_INVALID_DATA);
      track.requires_reordering_ = !std::is_sorted(order.begin(), order.end());
      // A later PTS supersedes an earlier picture. Only the final picture
      // in presentation order needs a duration to establish the track end.
      complete_duration &= CMTIME_IS_NUMERIC(track.samples_[order.back()].duration);
    }
    if (confirmed_end && complete_duration && end > 0)
      recording->duration_ = CMTimeMake(end, timescale);
    original_time = CMTimeMake(origin_ticks, timescale);
    return {KIRINO_OK, std::move(recording), {}};
  }
};

static WindowResult acquire_recording(const KirinoSource &source, const WindowRequest *window) {
  if (!source.info || !source.read || !source.retain || !source.release || !source.cancel)
    return failure(KIRINO_INVALID_DATA);
  const auto info = source.info(source.context);
  if (!info.finite || !info.length_known || !info.length)
    return failure(KIRINO_UNSUPPORTED);
  if (!window && info.length > max_bytes)
    return failure(KIRINO_LIMIT);
  if (info.seekable && !source.seek)
    return failure(KIRINO_INVALID_DATA);
  const bool byte_seek = window && window->byte_offset.has_value();
  const bool time_seek = window && window->presentation_time.has_value();
  const bool positioned = byte_seek || time_seek;
  const auto identity = window ? window->identity : nullptr;
  if ((positioned && (!identity || !info.seekable)) ||
      (time_seek &&
       (byte_seek || window->read_through_end || !CMTIME_IS_NUMERIC(*window->presentation_time) ||
        window->presentation_time->epoch != 0)))
    return failure(KIRINO_INVALID_DATA);
  if (identity && info.length != identity->length)
    return failure(KIRINO_SOURCE_CHANGED);
  try {
    MeteredSource meter(source, info);
    const auto callbacks = meter.borrowed_callbacks();
    auto status_of = [&](KirinoStatus status) {
      return meter.status() == KIRINO_OK ? status : meter.status();
    };
    const bool reopen_mmt = byte_seek && identity->outer == KIRINO_OUTER_TLV;
    uint64_t physical_start = 0;
    if (reopen_mmt) {
      const auto offset = *window->byte_offset;
      if (offset >= info.length || offset > uint64_t(INT64_MAX) ||
          !identity->mmt_timeline_origin_us)
        return failure(KIRINO_INVALID_DATA);
      const auto default_preroll = demux::byte_seek_preroll(max_bytes);
      const auto preroll =
          std::min(window->byte_preroll.value_or(default_preroll), default_preroll);
      physical_start = offset - std::min(offset, preroll);
      const auto moved =
          callbacks.seek(callbacks.context, int64_t(physical_start), KIRINO_SEEK_SET);
      if (moved.status != KIRINO_OK)
        return failure(moved.status);
    }

    auto source_identity = identity ? identity->source : nullptr;
    if (!source_identity) {
      KirinoSourceIdentity *raw_identity = nullptr;
      if (const auto status = kirino_source_identity_create(&raw_identity); status != KIRINO_OK)
        return failure(status);
      source_identity =
          std::shared_ptr<KirinoSourceIdentity>(raw_identity, kirino_source_identity_release);
    }
    KirinoInputConfig input_config{};
    input_config.identity = source_identity.get();
    input_config.wait_for_mmt_context = true;
    input_config.max_probe_bytes = input_config.max_retained_bytes = max_bytes;
    Handle<KirinoInput, kirino_input_release> input(nullptr, kirino_input_release);
    const auto probe_input = [&] {
      KirinoInput *raw = nullptr;
      const auto status = status_of(kirino_input_create(&callbacks, &input_config, &raw));
      input.reset(raw);
      return status == KIRINO_OK ? status_of(kirino_input_probe(input.get())) : status;
    };
    auto status = probe_input();
    if (status != KIRINO_OK)
      return failure(status);
    KirinoInputInfo classified{};
    kirino_input_info(input.get(), &classified);
    const bool mmt = classified.inner == KIRINO_INNER_MMT && classified.outer == KIRINO_OUTER_TLV;
    if (window && window->formats != RecordingFormats::all &&
        window->formats != (mmt ? RecordingFormats::mmts : RecordingFormats::transport))
      return failure(KIRINO_UNSUPPORTED);
    if (reopen_mmt && classified.observed_begin != physical_start)
      return failure(KIRINO_SOURCE_CHANGED);
    if (reopen_mmt && physical_start && !mmt)
      return failure(KIRINO_UNSUPPORTED);
    if (identity && classified.outer != identity->outer)
      return failure(KIRINO_SOURCE_CHANGED);
    if (!mmt) {
      if (classified.inner != KIRINO_INNER_TS)
        return failure(KIRINO_UNSUPPORTED);
      size_t stride;
      switch (classified.outer) {
      case KIRINO_OUTER_TS188:
        stride = 188;
        break;
      case KIRINO_OUTER_TS192:
        stride = 192;
        break;
      case KIRINO_OUTER_TS204:
        stride = 204;
        break;
      default:
        return failure(KIRINO_UNSUPPORTED);
      }
      // A recording can start in the middle of its first transport packet.
      if (classified.leading_bytes >= stride)
        return failure(KIRINO_UNSUPPORTED);
      if (!window && (info.length - classified.leading_bytes) % stride != 0)
        return failure(KIRINO_INVALID_DATA);
    }

    KirinoDemuxConfig config{};
    config.inspection = KIRINO_INSPECTION_PLAYBACK;
    config.max_prepare_bytes = config.max_recovery_bytes = max_bytes;
    if (identity)
      config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = identity->service}};
    if (reopen_mmt) {
      config.has_mmt_timeline_origin = true;
      config.mmt_timeline_origin_us = *identity->mmt_timeline_origin_us;
    }
    if (time_seek && !mmt)
      config.max_recovery_bytes =
          identity->ts_hevc_pid ? max_recording_read_bytes / 2 : max_ts_recovery_bytes;
    if (byte_seek && !mmt) {
      config.max_recovery_bytes =
          std::clamp(info.length / 2, uint64_t(128 * 1024), max_ts_recovery_bytes);
      if (window->read_through_end && *window->byte_offset < info.length) {
        const auto tail_bytes = info.length - *window->byte_offset;
        const auto recovery =
            2 * std::clamp(tail_bytes, uint64_t(64 * 1024), uint64_t(4 * 1024 * 1024));
        config.max_recovery_bytes = std::min(config.max_recovery_bytes, recovery);
      }
    }
    config.buffer_admission_context = &meter;
    config.buffer_admission = [](void *context, KirinoMediaKind, uint64_t projected) {
      return static_cast<MeteredSource *>(context)->admit(projected);
    };
    Handle<KirinoDemux, kirino_demux_destroy> demux(nullptr, kirino_demux_destroy);
    const auto open_demux = [&] {
      KirinoDemux *raw = nullptr;
      const auto opened =
          status_of(positioned && !mmt && identity->ts_hevc_pid
                        ? demux::open_ts_window(*input, config, {*identity->ts_hevc_pid}, &raw)
                        : kirino_demux_open_input(input.get(), &config, &raw, nullptr));
      demux.reset(raw);
      return opened;
    };
    status = open_demux();
    if (status != KIRINO_OK)
      return failure(status);

    if (positioned && !mmt) {
      // Establish the TS timestamp mapping from the original head before a
      // seek resets the demux epoch and starts another acquisition.
      KirinoPacket *first = nullptr;
      status = status_of(kirino_demux_next(demux.get(), &first));
      Handle<KirinoPacket, kirino_packet_release> head(first, kirino_packet_release);
      if (status != KIRINO_OK)
        return failure(status);
    }

    if (byte_seek && !reopen_mmt) {
      KirinoByteSeekResult seek{};
      // Choose the physical preroll directly so an access point near EOF
      // can still be reopened without moving its requested offset past EOF.
      status = status_of(api::boundary(
          [&] { return demux->seek_byte(*window->byte_offset, &seek, window->byte_preroll); }));
      if (status != KIRINO_OK)
        return failure(status);
      physical_start = seek.seek_offset;
    } else if (time_seek) {
      const auto target = CMTimeAdd(identity->origin, *window->presentation_time);
      if (!CMTIME_IS_NUMERIC(target) || target.value < 0)
        return failure(KIRINO_INVALID_DATA);
      KirinoTime actual{};
      status = status_of(
          kirino_demux_seek(demux.get(), {target.value, target.timescale, 0, true}, &actual));
      if (status != KIRINO_OK)
        return failure(status);
    }

    Handle<KirinoCatalog, kirino_catalog_release> catalog(nullptr, kirino_catalog_release);
    const auto read_catalog = [&] {
      KirinoCatalog *raw = nullptr;
      const auto read = kirino_demux_catalog(demux.get(), &raw);
      catalog.reset(raw);
      return read;
    };
    status = read_catalog();
    if (status != KIRINO_OK)
      return failure(status);
    const auto transport = mmt ? KIRINO_TRANSPORT_MMT : KIRINO_TRANSPORT_TS;
    if (!identity) {
      const auto &observed = *kirino_catalog_view(catalog.get());
      KirinoSISnapshot *raw_signalling = nullptr;
      if (mmt && observed.service_count > 1)
        kirino_demux_analysis_snapshot(demux.get(), 0, &raw_signalling);
      Handle<KirinoSISnapshot, kirino_si_snapshot_release> signalling(raw_signalling,
                                                                      kirino_si_snapshot_release);
      const auto selected = choose_service(
          observed, transport, signalling ? kirino_si_snapshot_view(signalling.get()) : nullptr);
      if (!selected.value)
        return failure(KIRINO_UNSUPPORTED);
      if (!same_id(selected, observed.selected_service)) {
        demux.reset();
        input.reset();
        const auto rewind = callbacks.seek(callbacks.context, 0, KIRINO_SEEK_SET);
        if (rewind.status != KIRINO_OK)
          return failure(rewind.status);
        if ((status = probe_input()) != KIRINO_OK)
          return failure(status);
        KirinoInputInfo replay{};
        kirino_input_info(input.get(), &replay);
        if (replay.outer != classified.outer || replay.inner != classified.inner ||
            replay.leading_bytes != classified.leading_bytes)
          return failure(KIRINO_SOURCE_CHANGED);
        config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = selected}};
        if ((status = open_demux()) != KIRINO_OK || (status = read_catalog()) != KIRINO_OK)
          return failure(status);
        if (!same_id(kirino_catalog_view(catalog.get())->selected_service, selected))
          return failure(KIRINO_SOURCE_CHANGED);
      }
    }
    const auto &view = *kirino_catalog_view(catalog.get());
    if (!view.selected_service.value)
      return failure(KIRINO_UNSUPPORTED);

    KirinoMediaCatalog *raw_initial_media = nullptr;
    const auto initial_status = kirino_demux_media_catalog(demux.get(), &raw_initial_media);
    Handle<KirinoMediaCatalog, kirino_media_catalog_release> initial_media(
        raw_initial_media, kirino_media_catalog_release);
    if (initial_status != KIRINO_OK)
      return failure(initial_status);
    const auto &initial_view = *kirino_media_catalog_view(initial_media.get());
    const bool follow_ts = window && !mmt;
    const KirinoMediaTrackView *rebound_video = nullptr, *rebound_audio = nullptr;
    if (identity) {
      if (!same_id(identity->service, view.selected_service))
        return failure(KIRINO_SOURCE_CHANGED);
      if (follow_ts) {
        rebound_video = resolve_ts_component(initial_view, identity->tracks[0], KIRINO_MEDIA_VIDEO);
        rebound_audio = resolve_ts_component(initial_view, identity->tracks[1], KIRINO_MEDIA_AUDIO);
        if (!rebound_video || !rebound_audio)
          return failure(KIRINO_UNSUPPORTED);
      }
    }
    const KirinoTrackView *video = nullptr, *audio = nullptr;
    int audio_priority = -1;
    for (const auto &track : std::span(view.tracks, view.track_count)) {
      if (!same_id(track.service, view.selected_service))
        continue;
      if (identity && !same_id(track.id, follow_ts ? rebound_video->id : identity->tracks[0].id) &&
          !same_id(track.id, follow_ts ? rebound_audio->id : identity->tracks[1].id))
        continue;
      if (!video && supported_video(track, transport))
        video = &track;
      if (supported_audio(track, transport)) {
        const auto *details = find_track(initial_view, track.id);
        if (!details)
          continue;
        const auto &metadata = details->audio;
        const int main_priority =
            metadata.has_main_component ? (metadata.main_component ? 2 : 0) : 1;
        const int priority = 2 * main_priority + (track.codec == KIRINO_CODEC_AAC_LATM);
        if (priority > audio_priority) {
          audio = &track;
          audio_priority = priority;
        }
      }
    }
    if (!video || !audio)
      return failure(KIRINO_UNSUPPORTED);
    const auto component = [&](const KirinoTrackView &track) {
      const auto *details = find_track(initial_view, track.id);
      return RecordingTrack{
          track.id, track.codec,
          details && details->has_component_tag ? std::optional(details->component_tag)
                                                : std::nullopt,
          track.transport.kind == KIRINO_TRANSPORT_TS ? std::optional(track.transport.value.ts.pid)
                                                      : std::nullopt};
    };
    const auto components =
        identity ? identity->tracks : std::array{component(*video), component(*audio)};
    RecordingBuilder builder;
    builder.identity = identity.get();
    if (window)
      builder.mix_checkpoints = window->mix_checkpoints;
    builder.canonical_mmt_time = mmt && window;
    builder.positioned = time_seek || (byte_seek && physical_start != 0);
    // A recording can change from stereo to dual mono well after the head.
    // Publish a stable audio codec and apply MAIN from the first acquisition.
    builder.pcm_audio = window || audio->codec == KIRINO_CODEC_AAC_LATM;
    auto active_video = *video;
    auto active_audio = *audio;
    bool ts_pid_changed =
        follow_ts && (active_video.transport.value.ts.pid != components[0].ts_pid ||
                      active_audio.transport.value.ts.pid != components[1].ts_pid);
    const auto finish = [&](bool at_end) {
      CMTime original = kCMTimeInvalid;
      auto result = builder.finish(view.epoch, identity ? identity->origin : kCMTimeInvalid, at_end,
                                   original);
      if (result.status != KIRINO_OK || !window)
        return result;
      const auto &first_video = result.recording->track(TrackKind::video).samples().front();
      std::optional<AdtsRestartHint> adts_restart;
      if (builder.adts_restart.core && builder.adts_restart.required_flags)
        adts_restart =
            AdtsRestartHint{*builder.adts_restart.core, builder.adts_restart.required_flags};
      std::optional<uint16_t> ts_hevc_pid;
      if (video->transport.kind == KIRINO_TRANSPORT_TS && video->codec == KIRINO_CODEC_HEVC)
        ts_hevc_pid = video->transport.value.ts.pid;
      std::optional<int64_t> mmt_origin;
      if (mmt && !identity) {
        int64_t native_origin = 0;
        const auto status = kirino_demux_mmt_timeline_origin(demux.get(), &native_origin);
        if (status != KIRINO_OK)
          return failure(status);
        mmt_origin = native_origin;
      }
      result.identity = identity ? identity
                                 : std::make_shared<const RecordingIdentity>(RecordingIdentity{
                                       source_identity, view.selected_service, components, original,
                                       info.length, classified.outer, first_video.source_offset,
                                       CMTimeAdd(original, first_video.decode), adts_restart,
                                       ts_hevc_pid, mmt_origin});
      result.physical_start = physical_start;
      result.confirmed_end = at_end;
      result.ts_pid_changed = ts_pid_changed;
      return result;
    };
    bool acquiring_adts = window && !mmt && audio->codec == KIRINO_CODEC_AAC;
    bool discarded_terminal_adts = false;
    KirinoVideoMetadata active_video_metadata{};
    if (const auto *details = find_track(initial_view, active_video.id))
      active_video_metadata = details->video;
    for (;;) {
      KirinoPacket *raw_packet = nullptr;
      status = status_of(kirino_demux_next(demux.get(), &raw_packet));
      Handle<KirinoPacket, kirino_packet_release> packet(raw_packet, kirino_packet_release);
      if (status != KIRINO_OK && status != KIRINO_END)
        return failure(status);

      KirinoMediaCatalog *raw_media = nullptr;
      const auto media_status = kirino_demux_media_catalog(demux.get(), &raw_media);
      Handle<KirinoMediaCatalog, kirino_media_catalog_release> media(raw_media,
                                                                     kirino_media_catalog_release);
      if (media_status != KIRINO_OK)
        return failure(media_status);
      const auto &media_view = *kirino_media_catalog_view(media.get());
      if (!same_id(media_view.selected_service, view.selected_service) ||
          (!builder.pcm_audio && kirino_demux_catalog_changed(demux.get(), catalog.get())))
        return failure(KIRINO_UNSUPPORTED);
      const auto *video_details =
          follow_ts ? resolve_ts_component(media_view, components[0], KIRINO_MEDIA_VIDEO)
                    : find_track(media_view, video->id);
      const auto *audio_details =
          follow_ts ? resolve_ts_component(media_view, components[1], KIRINO_MEDIA_AUDIO)
                    : find_track(media_view, audio->id);
      if (!follow_ts && (!video_details || !audio_details))
        return failure(KIRINO_UNSUPPORTED);
      if (status == KIRINO_END) {
        if (follow_ts &&
            (!video_details || !audio_details || !same_id(video_details->id, active_video.id) ||
             !same_id(audio_details->id, active_audio.id)))
          return failure(KIRINO_UNSUPPORTED);
        if (time_seek) {
          // A timestamp seek can prove the tail when the actual source range
          // is continuous from both tracks' first samples through physical EOF.
          const auto picture = builder.recording->track(TrackKind::video).samples();
          const auto sound = builder.recording->track(TrackKind::audio).samples();
          if (picture.empty() || sound.empty())
            return finish(false);
          const auto first = std::min(picture.front().source_offset, sound.front().source_offset);
          return finish(first >= 0 && uint64_t(first) < info.length &&
                        meter.complete_suffix(uint64_t(first)));
        }
        const bool covered = byte_seek ? meter.complete_suffix(physical_start) : meter.complete();
        if (!covered)
          return failure(status_of(KIRINO_IO_ERROR));
        return finish(true);
      }

      const auto &sample = *kirino_packet_view(packet.get());
      // PMT parsing can lead the packets already queued by the demuxer.
      // Keep the old component until the first usable sample of its replacement.
      const bool current_video = video_details && same_id(sample.track, video_details->id);
      const bool previous_video = follow_ts && video_details &&
                                  same_id(sample.track, active_video.id) &&
                                  (current_video || !find_track(media_view, active_video.id));
      const bool selected_video =
          previous_video ||
          (current_video && (!follow_ts || (sample.random_access && !sample.corrupt)));
      const bool selected_audio =
          audio_details && (same_id(sample.track, audio_details->id) ||
                            (follow_ts && same_id(sample.track, active_audio.id) &&
                             !find_track(media_view, active_audio.id)));
      if (selected_video) {
        auto expected = active_video;
        if (current_video) {
          expected.id = video_details->id;
          expected.transport = video_details->transport;
        }
        const auto &metadata = current_video ? video_details->video : active_video_metadata;
        const auto count = builder.recording->track(TrackKind::video).sample_count();
        const bool switched = !same_id(active_video.id, expected.id);
        std::optional<RecordingBuilder::VideoState> previous;
        if (switched) {
          previous.emplace(std::exchange(builder.video_state, {}));
          builder.video_state.recovering = true;
        }
        status = builder.append(*packet, view, expected, TrackKind::video, metadata);
        if (builder.recording->track(TrackKind::video).sample_count() > count) {
          ts_pid_changed |=
              follow_ts && active_video.transport.value.ts.pid != expected.transport.value.ts.pid;
          active_video = expected;
          active_video_metadata = metadata;
        } else if (previous) {
          builder.video_state = std::move(*previous);
        }
      } else if (selected_audio && window && sample.corrupt) {
        builder.forget_inherited_mix();
        builder.b32_config_verified = false;
      } else if (selected_audio) {
        // A TS acquisition can begin inside an AAC frame. Even a false sync
        // in that fragment advances the parser clock. Resume at a PES with
        // its own position and a complete ADTS frame before publishing PCM.
        if (acquiring_adts) {
          const auto header = demux::inspect_adts({sample.payload, sample.payload_size});
          if (sample.physical_offset < 0 || !header || header->size != sample.payload_size)
            continue;
          acquiring_adts = false;
        }
        if (discarded_terminal_adts)
          return failure(KIRINO_INVALID_DATA);
        // An incomplete AAC frame can end on a TS packet boundary. Wait
        // for demux EOF before publishing a window that omits it.
        discarded_terminal_adts = window && !mmt && meter.at_end() &&
                                  sample.codec == KIRINO_CODEC_AAC &&
                                  incomplete_adts_frame({sample.payload, sample.payload_size});
        if (!discarded_terminal_adts) {
          auto expected = active_audio;
          if (same_id(sample.track, audio_details->id)) {
            expected.id = audio_details->id;
            expected.transport = audio_details->transport;
          }
          const bool switched = !same_id(active_audio.id, expected.id);
          const bool pid_changed =
              follow_ts && active_audio.transport.value.ts.pid != expected.transport.value.ts.pid;
          using AudioTransition = RecordingBuilder::AudioTransition;
          auto transition = AudioTransition::unchanged;
          if (switched)
            transition =
                pid_changed ? AudioTransition::changed_pid : AudioTransition::restarted_component;
          status = builder.append(*packet, view, expected, TrackKind::audio, {}, transition);
          if (status == KIRINO_OK &&
              (!switched || builder.audio_run == kirino_packet_run(packet.get())->run_id)) {
            ts_pid_changed |= pid_changed;
            active_audio = expected;
          }
        }
      }
      if (status != KIRINO_OK)
        return failure(status);
      if (window && !window->read_through_end && !discarded_terminal_adts &&
          builder.window_ready(meter.read_bytes(), byte_seek, window->target,
                               identity ? identity->origin : kCMTimeInvalid))
        return finish(false);
    }
  } catch (const std::bad_alloc &) {
    return failure(KIRINO_NO_MEMORY);
  }
}

OpenResult open_recording(const KirinoSource &source) {
  auto result = acquire_recording(source, nullptr);
  return {result.status, std::move(result.recording)};
}

WindowResult open_recording_window(const KirinoSource &source, const WindowRequest &request) {
  return acquire_recording(source, &request);
}

bool AudioMixKey::operator==(const AudioMixKey &other) const noexcept {
  return source_offset == other.source_offset && source_end == other.source_end &&
         digest == other.digest && CMTimeCompare(access_unit_time, other.access_unit_time) == 0 &&
         CMTimeCompare(frame_time, other.frame_time) == 0 && sample_rate == other.sample_rate &&
         sample_count == other.sample_count && sample_format == other.sample_format &&
         planar == other.planar && channel_order == other.channel_order;
}

const Track &Recording::track(TrackKind kind) const noexcept {
  return tracks_[static_cast<size_t>(kind)];
}

CMTime Recording::duration() const noexcept { return duration_; }

CMFormatDescriptionRef Track::format() const noexcept { return format_at(0); }

std::span<const Sample> Track::samples() const noexcept { return samples_; }

std::span<const size_t> Track::presentation_order() const noexcept { return presentation_order_; }

bool Track::requires_reordering() const noexcept { return requires_reordering_; }

bool Track::is_pcm() const noexcept { return pcm_; }

size_t Track::sample_count() const noexcept { return sample_count_; }

size_t Track::first_contiguous_decode_index() const noexcept {
  return first_contiguous_decode_index_;
}

size_t Track::decode_index(size_t index, bool presentation) const noexcept {
  return presentation && !pcm_ ? presentation_order_[index] : index;
}

size_t Track::presentation_index(size_t decode_index) const noexcept {
  if (!requires_reordering_)
    return decode_index;
  return size_t(std::ranges::find(presentation_order_, decode_index) - presentation_order_.begin());
}

const Sample &Track::sample_block(size_t index) const noexcept {
  if (!pcm_)
    return samples_[index];
  return *std::prev(std::ranges::upper_bound(samples_, index, {}, &Sample::first_index_));
}

CMTime Track::timestamp(size_t index, bool presentation) const noexcept {
  const auto &sample = sample_block(index);
  auto time = presentation ? sample.presentation : sample.decode;
  if (pcm_)
    time.value +=
        int64_t(index - sample.first_index_) * (sample.duration.value / int64_t(sample.count_));
  return time;
}

CMTime Track::sample_duration(size_t index) const noexcept {
  const auto &sample = sample_block(index);
  auto duration = sample.duration;
  if (pcm_)
    duration.value /= int64_t(sample.count_);
  return duration;
}

CMFormatDescriptionRef Track::sample_format(size_t index) const noexcept {
  return format_at(sample_block(index).format_index_);
}

size_t Track::format_count() const noexcept { return formats_.size(); }

CMFormatDescriptionRef Track::format_at(size_t index) const noexcept {
  return formats_[index].get();
}

CMSampleBufferRef Track::copy_pcm_buffer(size_t first, size_t last) const {
  const auto &begin = sample_block(first);
  const auto format = format_at(begin.format_index_);
  const auto stride = begin.payload_.size() / begin.count_;
  const auto per_sample = sample_duration(first);
  const auto first_block = &begin;
  const auto *after = first_block;
  auto end = first;
  bool contiguous = true;
  auto expected = timestamp(first, true).value;
  while (after != samples_.data() + samples_.size() && after->first_index_ <= last &&
         after->format_index_ == begin.format_index_) {
    const auto start = std::max(first, after->first_index_);
    end = std::min(last + 1, after->first_index_ + after->count_);
    const auto pts =
        after->presentation.value + int64_t(start - after->first_index_) * per_sample.value;
    contiguous &= pts == expected;
    expected = pts + int64_t(end - start) * per_sample.value;
    ++after;
  }

  const auto count = end - first;
  const auto size = count * stride;
  CMBlockBufferRef raw_block = nullptr;
  const auto status = CMBlockBufferCreateWithMemoryBlock(
      kCFAllocatorDefault, nullptr, size, kCFAllocatorDefault, nullptr, 0, size,
      kCMBlockBufferAssureMemoryNowFlag, &raw_block);
  CFHandle<CMBlockBufferRef> block(raw_block);
  if (status != noErr)
    return nullptr;
  const CMSampleTimingInfo uniform{per_sample, timestamp(first, true), kCMTimeInvalid};
  std::vector<CMSampleTimingInfo> timings;
  if (!contiguous)
    timings.reserve(count);
  size_t offset = 0;
  for (auto *sample = first_block; sample != after; ++sample) {
    const auto start = std::max(first, sample->first_index_);
    const auto stop = std::min(end, sample->first_index_ + sample->count_);
    const auto length = (stop - start) * stride;
    const auto from = (start - sample->first_index_) * stride;
    if (CMBlockBufferReplaceDataBytes(sample->payload_.data() + from, block.get(), offset,
                                      length) != noErr)
      return nullptr;
    offset += length;
    if (!contiguous) {
      auto pts = sample->presentation;
      pts.value += int64_t(start - sample->first_index_) * per_sample.value;
      for (auto frame = start; frame < stop; ++frame) {
        timings.push_back({per_sample, pts, kCMTimeInvalid});
        pts.value += per_sample.value;
      }
    }
  }
  CMSampleBufferRef result = nullptr;
  if (CMSampleBufferCreateReady(
          kCFAllocatorDefault, block.get(), format, CFIndex(count), contiguous ? 1 : CFIndex(count),
          contiguous ? &uniform : timings.data(), 1, &stride, &result) != noErr)
    return nullptr;
  return result;
}

CMSampleBufferRef Track::copy_sample_buffer(size_t index) const {
  return copy_sample_buffer(index, index);
}

CMSampleBufferRef Track::copy_sample_buffer(size_t first, size_t last) const try {
  if (last < first || last >= sample_count_)
    return nullptr;
  if (pcm_)
    return copy_pcm_buffer(first, last);
  const auto format_index = samples_[first].format_index_;
  const auto first_sample = samples_.begin() + first;
  const auto after_sample =
      std::find_if(first_sample, samples_.begin() + last + 1,
                   [&](const auto &sample) { return sample.format_index_ != format_index; });
  const std::span samples(first_sample, after_sample);
  std::vector<size_t> sizes;
  std::vector<CMSampleTimingInfo> timings;
  sizes.reserve(samples.size());
  timings.reserve(samples.size());
  size_t size = 0;
  for (const auto &sample : samples) {
    sizes.push_back(sample.payload_.size());
    timings.push_back({sample.duration, sample.presentation, sample.decode});
    size += sizes.back();
  }

  CMBlockBufferRef raw_block = nullptr;
  auto status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, size,
                                                   kCFAllocatorDefault, nullptr, 0, size,
                                                   kCMBlockBufferAssureMemoryNowFlag, &raw_block);
  CFHandle<CMBlockBufferRef> block(raw_block);
  if (status != noErr)
    return nullptr;
  size_t offset = 0;
  for (const auto &sample : samples) {
    const auto &payload = sample.payload_;
    if (CMBlockBufferReplaceDataBytes(payload.data(), block.get(), offset, payload.size()) != noErr)
      return nullptr;
    offset += payload.size();
  }

  CMSampleBufferRef raw_buffer = nullptr;
  const auto count = static_cast<CFIndex>(samples.size());
  status =
      CMSampleBufferCreateReady(kCFAllocatorDefault, block.get(), format_at(format_index), count,
                                count, timings.data(), count, sizes.data(), &raw_buffer);
  CFHandle<CMSampleBufferRef> buffer(raw_buffer);
  if (status != noErr)
    return nullptr;
  auto attachments = CMSampleBufferGetSampleAttachmentsArray(buffer.get(), true);
  if (!attachments)
    return nullptr;
  for (CFIndex i = 0; i < count; ++i) {
    const auto &sample = samples[size_t(i)];
    auto dictionary = static_cast<CFMutableDictionaryRef>(
        const_cast<void *>(CFArrayGetValueAtIndex(attachments, i)));
    if (!sample.random_access)
      CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    if (sample.partial_sync)
      CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_PartialSync, kCFBooleanTrue);
    CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_DependsOnOthers,
                         sample.depends_on_others ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_IsDependedOnByOthers,
                         sample.is_depended_on_by_others ? kCFBooleanTrue : kCFBooleanFalse);
  }
  return buffer.release();
} catch (const std::bad_alloc &) {

  return nullptr;
}
} // namespace kirino::media_reader
