// SPDX-License-Identifier: MPL-2.0
#include "commercial/probe.hpp"
#include "commercial/detector.hpp"
#include "commercial/end_marker.hpp"
#include "commercial/grid_walk.hpp"
#include "commercial/scene.hpp"
#include "commercial/silence.hpp"
#include "commercial/window_source.hpp"
#include "kirino/decode.h"
#include "kirino/demux.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <utility>

namespace kirino::commercial {
namespace {
constexpr int kMaxAttempts = 4;
constexpr uint32_t kMaxReads = 64;
constexpr uint64_t kMaxBytes = uint64_t(256) * 1024 * 1024;
constexpr double kTransferFloorSeconds = 15;
constexpr double kMinWindowSeconds = 1.5;
constexpr double kShorterWindowSeconds = 0.5;
constexpr int64_t kCoverToleranceUs = 100'000;
constexpr double kOpenSilenceLeadSeconds = 0.2;
constexpr int64_t kMinPointGapUs = 1'000'000;
constexpr int64_t kMinWindowGapUs = 200'000;
constexpr int kMaxAgain = 1024;
constexpr unsigned kMaxSceneDecodes = 4;
constexpr double kEndMarkerLeadSeconds = 1.75;
constexpr double kEndMarkerTailSeconds = 1.5;
constexpr double kEndMarkerRetryShiftSeconds = 0.25;
constexpr int64_t kEndMarkerDelayUs = 2'500'000;
// The clock at a byte trails the audio there by up to the decoder's buffer.
constexpr double kEndMarkerClockLagSeconds = 1;

using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;

struct AudioTrack {
  KirinoTrackID id;
  uint16_t pid;
};

// Picks the audio track of audio_pid, or the service's first audio when the
// PMT no longer lists that PID.
std::optional<AudioTrack> audio_track(KirinoDemux *demux, uint16_t audio_pid) {
  KirinoCatalog *raw = nullptr;
  if (kirino_demux_catalog(demux, &raw) != KIRINO_OK)
    return std::nullopt;
  Catalog catalog(raw, kirino_catalog_release);
  const auto *view = kirino_catalog_view(catalog.get());
  std::optional<AudioTrack> first;
  for (size_t n = 0; n < view->track_count; ++n) {
    const auto &track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_AUDIO || track.service.value != view->selected_service.value ||
        track.transport.kind != KIRINO_TRANSPORT_TS)
      continue;
    const AudioTrack candidate{track.id, track.transport.value.ts.pid};
    if (candidate.pid == audio_pid)
      return candidate;
    if (!first)
      first = candidate;
  }
  return first;
}

struct Range {
  bool seen = false;
  bool continuous = true;
  int64_t first_us = 0, last_us = 0;
};

void observe(const KirinoFrameView &view, Range &range, Detector &detector) {
  if (view.kind != KIRINO_MEDIA_AUDIO || !view.pts.valid || view.pts.timescale <= 0 ||
      view.sample_rate <= 0 || view.sample_count <= 0) {
    range.continuous = false;
    return;
  }
  const int64_t begin = view.pts.value * 1'000'000 / view.pts.timescale;
  const int64_t end = begin + int64_t(view.sample_count) * 1'000'000 / view.sample_rate;
  if (view.pts_estimated || (range.seen && std::llabs(begin - range.last_us) > kMaxGapUs))
    range.continuous = false;
  if (!range.seen || begin < range.first_us)
    range.first_us = begin;
  if (!range.seen || end > range.last_us)
    range.last_us = end;
  range.seen = true;
  detector.feed_audio(view);
}

// Moves every frame the decoder holds into the detector.
bool receive(KirinoDecoder *decoder, Range &range, Detector &detector) {
  for (;;) {
    KirinoFrame *raw = nullptr;
    const auto status = kirino_decoder_receive(decoder, &raw);
    if (status == KIRINO_OK) {
      Frame frame(raw, kirino_frame_release);
      observe(*kirino_frame_view(frame.get()), range, detector);
      continue;
    }
    if (status == KIRINO_AGAIN || status == KIRINO_END || status == KIRINO_INVALID_DATA)
      return true;
    return false;
  }
}

void drain(KirinoDecoder *decoder, Range &range, Detector &detector) {
  for (;;) {
    const auto status = kirino_decoder_drain(decoder);
    if (!receive(decoder, range, detector) || status != KIRINO_AGAIN)
      return;
  }
}

Decoder open_decoder(const KirinoPacket *packet, uint64_t epoch) {
  const auto *run = kirino_packet_run(packet);
  if (!run)
    return {nullptr, kirino_decoder_destroy};
  KirinoDecodeConfig config{};
  config.epoch = epoch;
  KirinoDecoder *raw = nullptr;
  if (kirino_decoder_create(&run->track, &config, &raw, nullptr) != KIRINO_OK)
    return {nullptr, kirino_decoder_destroy};
  return {raw, kirino_decoder_destroy};
}
} // namespace

std::optional<WindowResult> decode_window(std::span<const uint8_t> bytes, uint16_t ts_service_id,
                                          uint16_t audio_pid, int64_t expected_us) {
  Memory memory{bytes};
  auto demux = open_probe_demux(memory, ts_service_id);
  if (!demux)
    return std::nullopt;
  const auto track = audio_track(demux.get(), audio_pid);
  if (!track)
    return std::nullopt;
  Detector detector;
  Range range;
  Decoder decoder(nullptr, kirino_decoder_destroy);
  uint64_t run_id = 0, epoch = 0;
  int again = 0;
  for (;;) {
    KirinoPacket *raw = nullptr;
    const auto status = kirino_demux_next(demux.get(), &raw);
    if (status == KIRINO_AGAIN && ++again < kMaxAgain)
      continue;
    if (status != KIRINO_OK)
      break;
    again = 0;
    Packet packet(raw, kirino_packet_release);
    const auto *view = kirino_packet_view(packet.get());
    if (view->track.value != track->id.value)
      continue;
    const auto *run = kirino_packet_run(packet.get());
    if (!run)
      continue;
    if (range.seen && (run->run_id != run_id || view->epoch != epoch || view->discontinuity))
      range.continuous = false;
    if (!decoder || run->run_id != run_id || view->epoch != epoch) {
      if (decoder)
        drain(decoder.get(), range, detector);
      decoder = open_decoder(packet.get(), view->epoch);
      run_id = run->run_id;
      epoch = view->epoch;
      if (!decoder)
        continue;
    }
    auto sent = kirino_decoder_send(decoder.get(), packet.get());
    while (sent == KIRINO_AGAIN) {
      if (!receive(decoder.get(), range, detector))
        break;
      sent = kirino_decoder_send(decoder.get(), packet.get());
    }
    if (!receive(decoder.get(), range, detector))
      break;
  }
  if (decoder)
    drain(decoder.get(), range, detector);
  if (!range.seen)
    return std::nullopt;
  const int64_t shift = near_expected(range.first_us, expected_us) - range.first_us;
  WindowResult result;
  result.first_us = range.first_us + shift;
  result.last_us = range.last_us + shift;
  result.continuous_audio = range.continuous;
  result.audio_pid = track->pid;
  // A run from the first audio is cut, so its center is later than the real one.
  const auto head = detector.head_silence_end();
  for (const auto &silence : detector.silences(range.last_us, 256))
    if (!head || silence.center_us >= *head)
      result.silences.push_back({silence.center_us + shift, silence.duration_us, false,
                                 range.continuous && track->pid == audio_pid});
  if (head)
    result.open_head_end_us = *head + shift;
  if (const auto open = detector.open_silence_start())
    result.open_silence_start_us = *open + shift;
  return result;
}

namespace {
using Kind = ProbeOutcome::Kind;
using HeldBytes = std::map<uint64_t, std::vector<uint8_t>>;

struct ByteRange {
  uint64_t begin, end;

  uint64_t size() const { return end - begin; }

  double middle() const { return double(begin) + double(size()) / 2; }
};

struct ProbeWindow {
  ByteRange requested;
  WindowResult audio;

  int64_t middle_us() const { return audio.first_us + (audio.last_us - audio.first_us) / 2; }
};

bool join_candidate(ProbePoint point, int64_t center, int64_t duration) {
  const auto early = point.time_us - center;
  return std::llabs(early) <= kGridHitUs ||
         (point.check == ProbeCheck::fade && early > kGridHitUs && early <= 1'000'000 &&
          duration >= 2'000'000 && duration <= 3'000'000);
}

std::optional<ByteRange> range_around_cut_silence(const ProbeWindow &previous,
                                                  const ProbeWindow &latest, ProbePoint point) {
  const auto *left = &previous;
  const auto *right = &latest;
  if (left->requested.begin > right->requested.begin)
    std::swap(left, right);
  if (left->requested.begin == right->requested.begin ||
      left->requested.end >= right->requested.end || left->requested.end < right->requested.begin)
    return std::nullopt;

  const auto &earlier = left->audio;
  const auto &later = right->audio;
  if (!earlier.open_silence_start_us || !later.open_head_end_us)
    return std::nullopt;
  const int64_t start = *earlier.open_silence_start_us;
  const int64_t end = *later.open_head_end_us;
  if (earlier.first_us >= start || end >= later.last_us ||
      std::max(start, later.first_us) >= std::min(earlier.last_us, end))
    return std::nullopt;
  // Each decode aligns the meter's 5 ms windows to its own first audio.
  if (start > later.first_us + kWindowUs || earlier.last_us > end + kWindowUs)
    return std::nullopt;
  if (!join_candidate(point, start + (end - start) / 2, end - start))
    return std::nullopt;
  return ByteRange{left->requested.begin, right->requested.end};
}

class Locator {
public:
  Locator(const KirinoCommercialWalkRequest &request, const KirinoCommercialReader &reader)
      : request_(request), reader_(reader) {
    for (int64_t center : std::span(request.anchors_us, request.anchor_count))
      anchors_.push_back({center, 0});
    known_[request.position_us] = double(request.position_byte);
  }

  ProbeOutcome probe(ProbePoint point) {
    const int64_t target = point.time_us;
    if (point.check == ProbeCheck::end_marker || point.check == ProbeCheck::fresh_end_marker)
      return confirm_end(target, point.check == ProbeCheck::fresh_end_marker, point.complete);
    if (point.check == ProbeCheck::extension && !extension_allowed_)
      return {};
    if (target <= request_.position_us)
      return {Kind::located, anchors_};
    if (resolved(target, point.complete))
      return {Kind::located, all_silences()};
    HeldBytes held;
    double predicted = predict(target);
    bool finishes_silence = false;
    bool tried_join = false;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
      if (predicted >= double(request_.source_length))
        return finish({Kind::ended, {}});
      const uint64_t count_max = window_bytes(attempt == 0 && shorten_next_ && !point.complete);
      const double half = double(count_max) / 2;
      const uint64_t offset = predicted > half ? uint64_t(predicted - half) : 0;
      const uint64_t count = std::min(count_max, request_.source_length - offset);
      if (auto stop = fetch(offset, count, held, finishes_silence))
        return finish(*std::move(stop));
      std::optional<WindowResult> window;
      {
        const auto bytes = assemble(held, offset, count);
        if (bytes.size() != count)
          extension_allowed_ = false;
        window = decode_window(bytes, request_.ts_service_id, request_.audio_pid, target);
        if (window) {
          if (!window->continuous_audio || window->audio_pid != request_.audio_pid)
            extension_allowed_ = false;
          if (point.check == ProbeCheck::extension && !extension_allowed_)
            return finish({Kind::unlocated, {}});
          if (bytes.size() != count)
            for (auto &silence : window->silences)
              silence.reliable_audio = false;
          const auto needs_lead_in = observe_scene(point, bytes, *window);
          if (!needs_lead_in.empty() && attempt == 0 && bytes.size() == count) {
            if (auto stop = complete_scene_lead_in(point, {offset, offset + count}, held, *window,
                                                   needs_lead_in))
              return finish(*std::move(stop));
          }
        }
      }
      if (!window)
        return finish({Kind::unlocated, {}});
      auto &latest =
          decoded_.emplace_back(ProbeWindow{{offset, offset + count}, std::move(*window)});
      const auto *previous = attempt == 0 ? nullptr : &decoded_[decoded_.size() - 2];
      const int64_t middle = latest.middle_us();
      const double middle_byte = latest.requested.middle();
      known_[middle] = middle_byte;
      bool located = resolved(target, point.complete);
      if (!located && previous && finishes_silence && !tried_join) {
        if (auto range = range_around_cut_silence(*previous, latest, point)) {
          tried_join = true;
          located = recover_silence(held, *range, point, latest.audio);
        }
      }
      if (located) {
        if (extension_allowed_ && std::any_of(latest.audio.silences.begin(),
                                              latest.audio.silences.end(), [&](const auto &s) {
                                                return std::llabs(s.center_us - target) <=
                                                       kGridHitUs;
                                              }))
          retain_window(held, {offset, offset + count});
        shorten_next_ = attempt == 0;
        return {Kind::located, all_silences()};
      }
      double rate = local_rate(target);
      if (previous && std::llabs(previous->middle_us() - middle) > kMinWindowGapUs)
        rate = clamp_rate((previous->requested.middle() - middle_byte) * 1e6 /
                          double(previous->middle_us() - middle));
      predicted = middle_byte + double(target - middle) / 1e6 * rate;
      const double half_window = double(window_bytes(false)) / 2;
      const auto &audio = latest.audio;
      const bool open_tail = open_tail_near(audio, target);
      const bool open_head = open_head_near(audio, target);
      finishes_silence = open_tail || open_head;
      // A narrow window can keep landing on the same edge. Leave overlap
      // for a joint decode and use the next attempt to reach the other edge.
      const bool advance =
          previous && (point.check == ProbeCheck::extension || point.check == ProbeCheck::fade);
      const double stride = double(count_max) - kOpenSilenceLeadSeconds * rate;
      if (open_tail) {
        // Starts just before the silence, so the window reaches past its end.
        const double start =
            middle_byte + double(*audio.open_silence_start_us - middle) / 1e6 * rate;
        predicted = start + half_window - kOpenSilenceLeadSeconds * rate;
        if (advance && open_tail_near(previous->audio, target))
          predicted = std::max(predicted, middle_byte + stride);
      } else if (open_head) {
        // Ends just after the silence, so the window starts before its start.
        const double end = middle_byte + double(*audio.open_head_end_us - middle) / 1e6 * rate;
        predicted = end - half_window + kOpenSilenceLeadSeconds * rate;
        if (advance && open_head_near(previous->audio, target))
          predicted = std::min(predicted, middle_byte - stride);
      }
    }
    shorten_next_ = false;
    return {Kind::unlocated, {}};
  }

  std::optional<uint64_t> byte_at(int64_t time_us) const {
    const double predicted = predict(time_us);
    if (request_.source_length == 0)
      return std::nullopt;
    return uint64_t(std::clamp(predicted, 0.0, double(request_.source_length - 1)));
  }

  uint32_t reads() const { return reads_; }

  uint64_t bytes() const { return bytes_; }

private:
  // The end-marker pass revisits several silences in time order. Move
  // complete, contiguous bytes into a bounded cache local to this walk.
  void retain_window(HeldBytes &held, ByteRange window) {
    auto first = held.upper_bound(window.begin);
    if (first == held.begin())
      return;
    --first;
    while (first != held.begin()) {
      auto before = std::prev(first);
      if (before->first + before->second.size() != first->first)
        break;
      first = before;
    }
    auto last = first;
    auto tail = first->first;
    while (last != held.end() && last->first == tail) {
      tail += last->second.size();
      ++last;
    }
    const uint64_t size = tail - first->first;
    if (tail < window.end || size > kMaxEndMarkerBytes ||
        retained_bytes_ + size > 2 * kMaxEndMarkerBytes)
      return;
    auto &saved = retained_.emplace_back();
    retained_bytes_ += size;
    while (first != last)
      saved.insert(held.extract(first++));
  }

  void reuse_for_marker(ByteRange marker, HeldBytes &held) {
    auto best = retained_.end();
    uint64_t saved = 0;
    bool split = false;
    for (auto it = retained_.begin(); it != retained_.end(); ++it) {
      const auto start = it->begin()->first;
      const auto end = it->rbegin()->first + it->rbegin()->second.size();
      // Always read at least once to observe cancellation or a changed source.
      if (end <= marker.begin || start >= marker.end ||
          (start <= marker.begin && end >= marker.end))
        continue;
      const bool middle = start > marker.begin && end < marker.end;
      const auto overlap = std::min(end, marker.end) - std::max(start, marker.begin);
      // Splitting a request costs another round trip. Bound both the number
      // of splits and the smallest saving that warrants the extra request.
      if (middle && (marker_splits_ >= 3 || overlap < marker.size() / 3 || reads_ + 2 > kMaxReads))
        continue;
      if (overlap > saved) {
        best = it;
        saved = overlap;
        split = middle;
      }
    }
    if (best == retained_.end())
      return;
    if (split)
      ++marker_splits_;
    held.swap(*best);
    retained_.erase(best);
    retained_bytes_ -= held.rbegin()->first + held.rbegin()->second.size() - held.begin()->first;
  }

  ProbeOutcome confirm_end(int64_t target, bool fresh_only, bool complete) {
    const double predicted = predict(target);
    if (predicted >= double(request_.source_length))
      return {};
    const double seconds = kEndMarkerLeadSeconds + kEndMarkerTailSeconds;
    const double span = std::min(seconds * request_.bytes_per_second, double(kMaxEndMarkerBytes));
    const double lead = span * (kEndMarkerLeadSeconds / seconds);
    uint64_t offset = predicted > lead ? uint64_t(predicted - lead) : 0;
    const uint64_t count = std::min(uint64_t(span), request_.source_length - offset);
    if (!count)
      return {};
    HeldBytes held;
    reuse_for_marker({offset, offset + count}, held);
    if (auto stop = fetch(offset, count, held, false))
      return *std::move(stop);
    std::vector<uint8_t> joined;
    if (held.size() > 1)
      joined = assemble(held, offset, count);
    std::span<const uint8_t> bytes = held.size() > 1 ? joined : held.begin()->second;
    if (bytes.size() != count)
      return {};
    auto audio = decode_window(bytes, request_.ts_service_id, request_.audio_pid, target);
    std::vector<uint8_t> shifted_bytes;
    if (audio && audio->audio_pid == request_.audio_pid && !audio->continuous_audio) {
      // A PTS discontinuity in the lead-in can precede an otherwise complete silence.
      // Retry once, reusing the overlap and charging only the missing tail to the walk.
      const double start =
          predicted - lead + kEndMarkerRetryShiftSeconds * request_.bytes_per_second;
      if (start <= double(offset) || start >= double(offset + count))
        return {};
      const auto shifted = uint64_t(start);
      if (shifted == offset)
        return {};
      const uint64_t size = std::min(uint64_t(span), request_.source_length - shifted);
      if (auto stop = fetch(shifted, size, held, false))
        return *std::move(stop);
      shifted_bytes = assemble(held, shifted, size);
      if (shifted_bytes.size() != size)
        return {};
      bytes = shifted_bytes;
      offset = shifted;
      audio = decode_window(bytes, request_.ts_service_id, request_.audio_pid, target);
    }
    if (!audio || !audio->continuous_audio || audio->audio_pid != request_.audio_pid)
      return {};
    const auto closest = std::min_element(audio->silences.begin(), audio->silences.end(),
                                          [&](const ProbeSilence &a, const ProbeSilence &b) {
                                            return std::llabs(a.center_us - target) <
                                                   std::llabs(b.center_us - target);
                                          });
    if (closest == audio->silences.end() ||
        std::llabs(closest->center_us - target) > kTightGridHitUs ||
        closest->center_us <= request_.position_us)
      return {};
    const int64_t interval_end = closest->center_us + kEndMarkerDelayUs;
    const EndMarkerInterval interval{closest->center_us + closest->duration_us / 2,
                                     complete ? interval_end
                                              : std::min(audio->last_us, interval_end)};
    auto marker = check_break_end_marker(bytes, request_.ts_service_id, audio->audio_pid, interval,
                                         fresh_only);
    if (complete && marker != EndMarkerStatus::confirmed && marker != EndMarkerStatus::absent) {
      // An end or its closing clock can still follow. Read the rest once.
      const double seconds_left =
          std::max(0., double(interval_end - audio->last_us) / 1e6) + kEndMarkerClockLagSeconds;
      const uint64_t size =
          std::min({bytes.size() + uint64_t(seconds_left * request_.bytes_per_second),
                    kMaxCompleteEndMarkerBytes, request_.source_length - offset});
      if (auto stop = fetch(offset, size, held, false))
        return *std::move(stop);
      const auto extended = assemble(held, offset, size);
      if (extended.size() != size)
        return {};
      marker = check_break_end_marker(extended, request_.ts_service_id, audio->audio_pid, interval,
                                      fresh_only);
      if (marker == EndMarkerStatus::partial)
        return {};
    }
    if (marker == EndMarkerStatus::unavailable)
      return {};
    if (marker != EndMarkerStatus::confirmed)
      return {Kind::located, {}};
    known_[audio->first_us + (audio->last_us - audio->first_us) / 2] =
        ByteRange{offset, offset + bytes.size()}.middle();
    return {Kind::located, {}, closest->center_us};
  }

  SceneWindow sample_scene(ProbePoint point, std::span<const uint8_t> bytes,
                           const WindowResult &window) {
    if (point.check != ProbeCheck::scene || !window.continuous_audio ||
        scene_decodes_ >= kMaxSceneDecodes || bytes.size() > kMaxSceneWindowBytes ||
        std::none_of(window.silences.begin(), window.silences.end(),
                     [&](const ProbeSilence &silence) {
                       return short_silence_near(silence, point.time_us);
                     }))
      return {};
    ++scene_decodes_;
    return decode_scene_window(bytes, request_.ts_service_id, point.time_us);
  }

  std::vector<size_t> observe_scene(ProbePoint point, std::span<const uint8_t> bytes,
                                    WindowResult &window) {
    const auto scene = sample_scene(point, bytes, window);
    std::vector<size_t> needs_lead_in;
    if (scene.empty())
      return needs_lead_in;
    for (size_t i = 0; i < window.silences.size(); ++i) {
      auto &silence = window.silences[i];
      if (!short_silence_near(silence, point.time_us))
        continue;
      const auto evidence = scene_evidence(scene, silence.center_us, silence.duration_us);
      silence.continuous_scene = evidence == SceneEvidence::continuous;
      if (evidence == SceneEvidence::needs_lead_in)
        needs_lead_in.push_back(i);
    }
    return needs_lead_in;
  }

  std::optional<ProbeOutcome> complete_scene_lead_in(ProbePoint point, ByteRange range,
                                                     HeldBytes &held, WindowResult &window,
                                                     std::span<const size_t> needs_lead_in) {
    if (tried_scene_lead_in_ || scene_decodes_ >= kMaxSceneDecodes ||
        range.size() >= kMaxSceneWindowBytes)
      return std::nullopt;
    const uint64_t prefix =
        std::min({range.begin, range.size(), kMaxSceneWindowBytes - range.size()});
    if (!prefix)
      return std::nullopt;
    tried_scene_lead_in_ = true;
    if (auto stop = fetch(range.begin - prefix, prefix, held, false)) {
      if (stop->kind == Kind::source_changed || stop->kind == Kind::cancelled)
        return stop;
      return std::nullopt;
    }
    const auto bytes = assemble(held, range.begin - prefix, range.size() + prefix);
    if (bytes.size() != range.size() + prefix)
      return std::nullopt;
    const auto extended =
        decode_window(bytes, request_.ts_service_id, request_.audio_pid, point.time_us);
    if (!extended || extended->audio_pid != window.audio_pid)
      return std::nullopt;
    const auto scene = sample_scene(point, bytes, *extended);
    for (size_t index : needs_lead_in) {
      auto &silence = window.silences[index];
      if (scene_evidence(scene, silence.center_us, silence.duration_us) !=
          SceneEvidence::continuous)
        continue;
      silence.continuous_scene = std::any_of(
          extended->silences.begin(), extended->silences.end(), [&](const ProbeSilence &other) {
            return other.duration_us < kSceneSilenceLimitUs &&
                   std::llabs(other.center_us - silence.center_us) <=
                       std::min(other.duration_us, silence.duration_us) / 2;
          });
    }
    return std::nullopt;
  }

  static bool short_silence_near(const ProbeSilence &silence, int64_t target) {
    return silence.duration_us < kSceneSilenceLimitUs &&
           std::llabs(silence.center_us - target) <= kGridHitUs;
  }

  bool recover_silence(const HeldBytes &held, ByteRange range, ProbePoint point,
                       WindowResult &audio) {
    const auto bytes = assemble(held, range.begin, range.size());
    if (bytes.size() != range.size())
      return false;
    auto joined = decode_window(bytes, request_.ts_service_id, request_.audio_pid, point.time_us);
    if (!joined)
      return false;
    if (joined->audio_pid == audio.audio_pid)
      observe_scene(point, bytes, *joined);
    const auto before = audio.silences.size();
    std::copy_if(joined->silences.begin(), joined->silences.end(),
                 std::back_inserter(audio.silences), [&](const ProbeSilence &silence) {
                   return join_candidate(point, silence.center_us, silence.duration_us);
                 });
    return audio.silences.size() > before;
  }

  ProbeOutcome finish(ProbeOutcome outcome) {
    shorten_next_ = false;
    return outcome;
  }

  uint64_t window_bytes(bool shorter) const {
    double seconds = double(request_.probe_window_ms) / 1000.0;
    if (shorter)
      seconds = std::max(kMinWindowSeconds, seconds - kShorterWindowSeconds);
    return uint64_t(seconds * request_.bytes_per_second);
  }

  double clamp_rate(double rate) const {
    return std::clamp(rate, 0.5 * request_.bytes_per_second, 1.5 * request_.bytes_per_second);
  }

  double local_rate(int64_t target) const {
    // The two known points nearest the target.
    const std::pair<const int64_t, double> *near = nullptr, *next = nullptr;
    for (const auto &point : known_) {
      const auto distance = std::llabs(point.first - target);
      if (!near || distance < std::llabs(near->first - target)) {
        next = near;
        near = &point;
      } else if (!next || distance < std::llabs(next->first - target)) {
        next = &point;
      }
    }
    if (near && next && std::llabs(near->first - next->first) > kMinPointGapUs)
      return clamp_rate((near->second - next->second) * 1e6 / double(near->first - next->first));
    return clamp_rate(request_.bytes_per_second);
  }

  double predict(int64_t target) const {
    auto hi = known_.upper_bound(target);
    const bool has_lo = hi != known_.begin();
    if (has_lo && hi != known_.end()) {
      auto lo = std::prev(hi);
      if (hi->first - lo->first > kMinPointGapUs) {
        const double fraction = double(target - lo->first) / double(hi->first - lo->first);
        return lo->second + (hi->second - lo->second) * fraction;
      }
    }
    const auto base = has_lo ? std::prev(hi) : known_.begin();
    return base->second + double(target - base->first) / 1e6 * local_rate(target);
  }

  // A silence still open at the window's end continues past it, so there is no
  // upper bound on the target.
  static bool open_tail_near(const WindowResult &window, int64_t target) {
    return window.open_silence_start_us && target >= *window.open_silence_start_us - kGridHitUs;
  }

  static bool open_head_near(const WindowResult &window, int64_t target) {
    return window.open_head_end_us && target <= *window.open_head_end_us + kGridHitUs;
  }

  // A silence within 0.6 s, or a window that covers the target. A window that
  // cuts a silence near the target says nothing about that silence. A complete
  // answer also needs audio across the whole tolerance on both sides.
  bool resolved(int64_t target, bool complete) const {
    for (const auto &window : decoded_)
      for (const auto &silence : window.audio.silences)
        if (std::llabs(silence.center_us - target) <= kGridHitUs)
          return true;
    for (const auto &decoded : decoded_) {
      const auto &window = decoded.audio;
      const int64_t margin = complete ? kGridHitUs : -kCoverToleranceUs;
      if (window.first_us + margin <= target && target <= window.last_us - margin &&
          !open_tail_near(window, target) && !open_head_near(window, target))
        return true;
    }
    return false;
  }

  std::vector<ProbeSilence> all_silences() const {
    std::vector<ProbeSilence> out;
    for (const auto &window : decoded_)
      out.insert(out.end(), window.audio.silences.begin(), window.audio.silences.end());
    std::sort(out.begin(), out.end(), [](const ProbeSilence &a, const ProbeSilence &b) {
      return a.center_us < b.center_us;
    });
    return out;
  }

  // Reads the parts of [offset, offset + count) that are not held yet.
  std::optional<ProbeOutcome> fetch(uint64_t offset, uint64_t count, HeldBytes &held,
                                    bool finishes_silence) {
    const uint64_t end = offset + count;
    uint64_t at = offset;
    while (at < end) {
      auto chunk = held.upper_bound(at);
      if (chunk != held.begin()) {
        auto before = std::prev(chunk);
        if (at < before->first + before->second.size()) {
          at = before->first + before->second.size();
          continue;
        }
      }
      const uint64_t gap_end = chunk == held.end() ? end : std::min(end, chunk->first);
      auto stop = read(at, gap_end - at, held, finishes_silence);
      if (stop)
        return stop;
      if (held.at(at).size() != gap_end - at)
        break;
      at = gap_end;
    }
    return std::nullopt;
  }

  // A retry for a silence a window cut is exempt from the transfer limit only:
  // the silence is already in hand, and the read and byte budgets still apply.
  std::optional<ProbeOutcome> read(uint64_t offset, uint64_t count, HeldBytes &held,
                                   bool finishes_silence) {
    furthest_ = std::max(furthest_, offset + count);
    const uint64_t distance =
        furthest_ > request_.position_byte ? furthest_ - request_.position_byte : 0;
    const uint64_t floor = uint64_t(kTransferFloorSeconds * request_.bytes_per_second);
    if (reads_ >= kMaxReads || bytes_ + count > kMaxBytes ||
        (!finishes_silence && bytes_ + count > std::max(distance, floor)))
      return ProbeOutcome{Kind::budget_exhausted, {}};
    ++reads_;
    bytes_ += count;
    std::vector<uint8_t> buffer(count);
    size_t received = 0;
    const auto status =
        reader_.read(reader_.context, offset, size_t(count), buffer.data(), &received);
    switch (status) {
    case KIRINO_OK:
      break;
    case KIRINO_SOURCE_CHANGED:
      return ProbeOutcome{Kind::source_changed, {}};
    case KIRINO_CANCELLED:
      return ProbeOutcome{Kind::cancelled, {}};
    default:
      return ProbeOutcome{Kind::failed, {}};
    }
    if (received > count)
      return ProbeOutcome{Kind::failed, {}};
    buffer.resize(received);
    held.emplace(offset, std::move(buffer));
    return std::nullopt;
  }

  // The contiguous bytes held from offset.
  static std::vector<uint8_t> assemble(const HeldBytes &held, uint64_t offset, uint64_t count) {
    std::vector<uint8_t> out;
    out.reserve(count);
    uint64_t at = offset;
    const uint64_t end = offset + count;
    while (at < end) {
      auto chunk = held.upper_bound(at);
      if (chunk == held.begin())
        break;
      --chunk;
      if (at >= chunk->first + chunk->second.size())
        break;
      const size_t skip = size_t(at - chunk->first);
      const size_t take = size_t(std::min<uint64_t>(end - at, chunk->second.size() - skip));
      out.insert(out.end(), chunk->second.begin() + std::ptrdiff_t(skip),
                 chunk->second.begin() + std::ptrdiff_t(skip + take));
      at += take;
    }
    return out;
  }

  KirinoCommercialWalkRequest request_;
  KirinoCommercialReader reader_;
  std::vector<ProbeSilence> anchors_;
  std::map<int64_t, double> known_; // Located (time, byte) points.
  std::vector<ProbeWindow> decoded_;
  std::vector<HeldBytes> retained_;
  uint64_t retained_bytes_ = 0;
  unsigned marker_splits_ = 0;
  unsigned scene_decodes_ = 0;
  bool tried_scene_lead_in_ = false;
  uint32_t reads_ = 0;
  uint64_t bytes_ = 0;
  uint64_t furthest_ = 0;
  bool shorten_next_ = false;
  bool extension_allowed_ = true;
};

KirinoCommercialWalkReason c_reason(WalkReason reason) {
  switch (reason) {
  case WalkReason::grid_ended:
    return KIRINO_WALK_GRID_ENDED;
  case WalkReason::budget_exhausted:
    return KIRINO_WALK_BUDGET_EXHAUSTED;
  case WalkReason::source_ended:
    return KIRINO_WALK_SOURCE_ENDED;
  case WalkReason::read_failed:
    return KIRINO_WALK_READ_FAILED;
  case WalkReason::source_changed:
    return KIRINO_WALK_SOURCE_CHANGED;
  case WalkReason::cancelled:
    return KIRINO_WALK_CANCELLED;
  }
  return KIRINO_WALK_READ_FAILED;
}
} // namespace

void run_walk(const KirinoCommercialWalkRequest &request, const KirinoCommercialReader &reader,
              KirinoCommercialWalkResult &result) {
  Locator locator(request, reader);
  WalkOptions options;
  options.effort = request.search_effort == KIRINO_COMMERCIAL_SEARCH_THOROUGH
                       ? SearchEffort::thorough
                       : SearchEffort::economical;
  if (request.walked_anchor_count)
    options.max_walked_anchors = request.walked_anchor_count;
  const Probe probe = [&](ProbePoint point) { return locator.probe(point); };
  auto walked = walk_grid(std::span<const int64_t>(request.anchors_us, request.anchor_count),
                          request.position_us, probe, options);
  // Additional reads refine the byte estimates. Preserve the original landing
  // byte as well as its time unless the complete extension was observed.
  auto byte = walked.end_us ? locator.byte_at(*walked.end_us) : std::nullopt;
  if (walked.short_spot != ShortSpot::none && walked.end_us) {
    const auto extended = follow_short_spot(*walked.end_us, probe, walked.short_spot);
    if (extended.end_us && extended.end_us != walked.end_us)
      byte = locator.byte_at(*extended.end_us);
    walked = extended;
  }
  result = {};
  result.reason = c_reason(walked.reason);
  result.reads = locator.reads();
  result.bytes = locator.bytes();
  if (walked.end_us) {
    result.has_end = true;
    result.end_us = *walked.end_us;
    if (byte) {
      result.has_end_byte = true;
      result.end_byte = *byte;
    }
  }
}
} // namespace kirino::commercial
