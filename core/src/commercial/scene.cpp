// SPDX-License-Identifier: MPL-2.0
#include "commercial/scene.hpp"
#include "api/frame_internal.hpp"
#include "commercial/window_source.hpp"
#include "timing/timestamp_domain.hpp"
#include <array>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <utility>
extern "C" {
#include <libswscale/swscale.h>
}

namespace kirino::commercial {
namespace {
constexpr int kWidth = 320;
constexpr int kHeight = 180;
constexpr size_t kPixels = size_t(kWidth) * kHeight;
constexpr int64_t kSamplePeriodUs = 199'000;
constexpr int64_t kFrameGapUs = 100'000;
constexpr int64_t kSampleGapUs = 250'000;
constexpr int64_t kSilencePaddingUs = 100'000;
constexpr int64_t kMaxMissingLeadUs = 1'000'000;
constexpr double kMaxDifference = 8;
constexpr double kMinVariance = 8 * 8;
constexpr int kBlackLuma = 24;
constexpr int kMaxVideoPackets = 160;
constexpr int kMaxVideoFrames = 160;
constexpr int kMaxAgain = 1024;
constexpr int kMaxDecoderRetries = 4;
constexpr KirinoVideoLimits kSceneVideoLimits{16 * 1024 * 1024, 64 * 1024 * 1024, 16};

using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;
using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;

Catalog read_catalog(KirinoDemux *demux) {
  KirinoCatalog *raw = nullptr;
  if (kirino_demux_catalog(demux, &raw) != KIRINO_OK)
    return {nullptr, kirino_catalog_release};
  return {raw, kirino_catalog_release};
}

std::optional<KirinoTrackID> sole_video_track(const KirinoCatalogView &view) {
  std::optional<KirinoTrackID> video;
  for (size_t i = 0; i < view.track_count; ++i) {
    const auto &track = view.tracks[i];
    if (track.kind != KIRINO_MEDIA_VIDEO || track.service.value != view.selected_service.value ||
        track.transport.kind != KIRINO_TRANSPORT_TS)
      continue;
    if (video)
      return std::nullopt;
    video = track.id;
  }
  return video;
}

class Sampler {
public:
  explicit Sampler(int64_t expected_us) : expected_us_(expected_us) {}

  void discontinuity() {
    last_frame_.reset();
    ++segment_;
  }

  void observe(const KirinoFrame &frame) {
    const auto &view = *kirino_frame_view(&frame);
    int64_t time_us = 0;
    if (!frame.native || frame.native->decode_error_flags || view.pts_estimated ||
        !view.pts.valid || view.pts.timescale <= 0 ||
        !time::rescale_to_microseconds(view.pts.value, {1, uint32_t(view.pts.timescale)},
                                       time_us)) {
      discontinuity();
      return;
    }
    time_us = near_expected(time_us, expected_us_);
    if (last_frame_ && (time_us <= *last_frame_ || time_us - *last_frame_ > kFrameGapUs ||
                        format_ != view.format_id))
      discontinuity();
    last_frame_ = time_us;
    format_ = view.format_id;
    const bool previous_sample = !samples.empty() && samples.back().segment == segment_;
    if (previous_sample && time_us - samples.back().time_us < kSamplePeriodUs)
      return;
    if (!scale_luma(view)) {
      discontinuity();
      return;
    }

    uint64_t sum = 0, squared = 0, difference = 0;
    size_t black = 0;
    for (size_t i = 0; i < kPixels; ++i) {
      const int value = current_[i];
      sum += value;
      squared += value * value;
      black += value <= kBlackLuma;
      if (previous_sample)
        difference += std::abs(value - previous_[i]);
    }
    const double mean = double(sum) / kPixels;
    const bool detailed =
        double(squared) / kPixels - mean * mean >= kMinVariance && black * 5 < kPixels * 4;
    samples.push_back({time_us, double(difference) / kPixels, segment_, detailed});
    previous_.swap(current_);
  }

  SceneWindow samples;

private:
  bool scale_luma(const KirinoFrameView &view) {
    if ((view.pixel_format != KIRINO_PIXEL_YUV420P && view.pixel_format != KIRINO_PIXEL_NV12) ||
        view.width <= 0 || view.height <= 0 || !view.planes || view.plane_count == 0)
      return false;
    const auto &luma = view.planes[0];
    if (!luma.data || luma.stride < view.width ||
        luma.size < size_t(view.height - 1) * size_t(luma.stride) + size_t(view.width))
      return false;
    scale_.reset(sws_getCachedContext(scale_.release(), view.width, view.height, AV_PIX_FMT_GRAY8,
                                      kWidth, kHeight, AV_PIX_FMT_GRAY8, SWS_AREA, nullptr, nullptr,
                                      nullptr));
    if (!scale_)
      return false;
    const std::array<const uint8_t *, 4> src{luma.data};
    const std::array<int, 4> src_stride{luma.stride};
    const std::array<uint8_t *, 4> dst{current_.data()};
    const std::array<int, 4> dst_stride{kWidth};
    return sws_scale(scale_.get(), src.data(), src_stride.data(), 0, view.height, dst.data(),
                     dst_stride.data()) == kHeight;
  }

  int64_t expected_us_;
  std::optional<int64_t> last_frame_;
  uint64_t format_ = 0;
  unsigned segment_ = 0;
  std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scale_{nullptr, sws_freeContext};
  std::vector<uint8_t> previous_ = std::vector<uint8_t>(kPixels);
  std::vector<uint8_t> current_ = std::vector<uint8_t>(kPixels);
};

bool covers_continuously(std::span<const SceneSample> segment, int64_t start, int64_t end) {
  const auto after_start = std::upper_bound(
      segment.begin(), segment.end(), start,
      [](int64_t time, const SceneSample &sample) { return time < sample.time_us; });
  if (after_start == segment.begin() || !std::prev(after_start)->has_detail)
    return false;
  for (auto at = after_start; at != segment.end(); ++at) {
    if (!at->has_detail || at->mean_difference > kMaxDifference ||
        at->time_us - std::prev(at)->time_us > kSampleGapUs)
      return false;
    if (at->time_us >= end)
      return true;
  }
  return false;
}
} // namespace

SceneWindow decode_scene_window(std::span<const uint8_t> bytes, uint16_t service_id,
                                int64_t expected_us) {
  if (bytes.empty() || bytes.size() > kMaxSceneWindowBytes)
    return {};
  Memory memory{bytes};
  auto demux = open_probe_demux(memory, service_id);
  if (!demux)
    return {};
  auto catalog = read_catalog(demux.get());
  if (!catalog)
    return {};
  const auto &initial = *kirino_catalog_view(catalog.get());
  const auto track = sole_video_track(initial);
  const auto service = initial.selected_service;
  const auto catalog_epoch = initial.epoch;
  if (!track)
    return {};
  KirinoVideoBudget *raw_budget = nullptr;
  if (kirino_video_budget_create(&kSceneVideoLimits, &raw_budget) != KIRINO_OK)
    return {};
  const std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> budget(
      raw_budget, kirino_video_budget_release);
  Sampler sampler(expected_us);
  Decoder decoder(nullptr, kirino_decoder_destroy);
  int frames = 0;
  const auto receive = [&] {
    while (frames < kMaxVideoFrames) {
      KirinoFrame *raw = nullptr;
      const auto status = kirino_decoder_receive(decoder.get(), &raw);
      if (status == KIRINO_AGAIN || status == KIRINO_END)
        return true;
      if (status != KIRINO_OK) {
        sampler.discontinuity();
        return status == KIRINO_INVALID_DATA;
      }
      Frame frame(raw, kirino_frame_release);
      sampler.observe(*frame);
      ++frames;
    }
    return false;
  };
  uint64_t run_id = 0, epoch = 0;
  int again = 0, video_packets = 0;
  while (video_packets < kMaxVideoPackets && frames < kMaxVideoFrames) {
    KirinoPacket *raw = nullptr;
    const auto status = kirino_demux_next(demux.get(), &raw);
    if (status == KIRINO_AGAIN && ++again < kMaxAgain)
      continue;
    if (status != KIRINO_OK)
      break;
    again = 0;
    Packet packet(raw, kirino_packet_release);
    if (kirino_demux_catalog_changed(demux.get(), catalog.get())) {
      auto updated = read_catalog(demux.get());
      if (!updated)
        return {};
      const auto &view = *kirino_catalog_view(updated.get());
      const auto video = sole_video_track(view);
      if (!video || video->value != track->value || view.epoch != catalog_epoch ||
          view.selected_service.value != service.value ||
          view.selected_service.source.value != service.source.value)
        return {};
      catalog = std::move(updated);
    }
    const auto &view = *kirino_packet_view(packet.get());
    if (view.track.value != track->value)
      continue;
    ++video_packets;
    const auto *run = kirino_packet_run(packet.get());
    if (!run || view.corrupt || view.discontinuity || run->run_id != run_id ||
        view.epoch != epoch) {
      decoder.reset();
      sampler.discontinuity();
    }
    if (!run || view.corrupt)
      continue;
    if (!decoder) {
      if (!view.random_access)
        continue;
      KirinoDecodeConfig config{};
      config.video_path = KIRINO_DECODE_SOFTWARE;
      config.epoch = view.epoch;
      config.max_packet_bytes = kMaxSceneWindowBytes;
      config.max_frame_bytes = kSceneVideoLimits.max_image_bytes;
      config.video_budget = budget.get();
      KirinoDecoder *opened = nullptr;
      if (kirino_decoder_create(&run->track, &config, &opened, nullptr) != KIRINO_OK)
        break;
      decoder.reset(opened);
      run_id = run->run_id;
      epoch = view.epoch;
    }
    auto sent = kirino_decoder_send(decoder.get(), packet.get());
    for (int i = 0; sent == KIRINO_AGAIN && i < kMaxDecoderRetries && receive(); ++i)
      sent = kirino_decoder_send(decoder.get(), packet.get());
    if (sent == KIRINO_INVALID_DATA) {
      sampler.discontinuity();
      continue;
    }
    if (sent != KIRINO_OK || !receive())
      break;
  }
  if (decoder && video_packets < kMaxVideoPackets && frames < kMaxVideoFrames) {
    for (int i = 0; i < kMaxDecoderRetries; ++i) {
      const auto status = kirino_decoder_drain(decoder.get());
      if (!receive() || status != KIRINO_AGAIN)
        break;
    }
  }
  return std::move(sampler.samples);
}

SceneEvidence scene_evidence(const SceneWindow &window, int64_t center_us, int64_t duration_us) {
  if (window.empty())
    return SceneEvidence::unknown;
  const int64_t start = center_us - duration_us / 2 - kSilencePaddingUs;
  const int64_t end = start + duration_us + 2 * kSilencePaddingUs;
  bool overlaps = false;
  bool continuous = false;
  for (std::span<const SceneSample> remaining = window; !remaining.empty();) {
    const unsigned id = remaining.front().segment;
    const auto next =
        std::find_if(remaining.begin(), remaining.end(),
                     [id](const SceneSample &sample) { return sample.segment != id; });
    const size_t size = size_t(next - remaining.begin());
    const auto segment = remaining.first(size);
    if (segment.front().time_us <= end && segment.back().time_us >= start) {
      if (overlaps)
        return SceneEvidence::unknown;
      overlaps = true;
      continuous = covers_continuously(segment, start, end);
    }
    remaining = remaining.subspan(size);
  }
  if (continuous)
    return SceneEvidence::continuous;
  const auto earliest = std::min_element(
      window.begin(), window.end(),
      [](const SceneSample &a, const SceneSample &b) { return a.time_us < b.time_us; });
  if (earliest->time_us > start && earliest->time_us <= end + kMaxMissingLeadUs) {
    const auto tail_end = std::find_if(earliest, window.end(), [&](const SceneSample &sample) {
      return sample.segment != earliest->segment;
    });
    const bool usable_tail = earliest->time_us >= end ? earliest->has_detail
                                                      : covers_continuously({earliest, tail_end},
                                                                            earliest->time_us, end);
    if (usable_tail)
      return SceneEvidence::needs_lead_in;
  }
  return SceneEvidence::unknown;
}
} // namespace kirino::commercial
