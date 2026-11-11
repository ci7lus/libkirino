// SPDX-License-Identifier: MPL-2.0
#include "commercial/probe.hpp"
#include "commercial/detector.hpp"
#include "commercial/grid_walk.hpp"
#include "commercial/silence.hpp"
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
constexpr double kPtsPeriodUs = double(int64_t(1) << 33) * 1'000'000.0 / 90000.0;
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
constexpr uint64_t kMinPrepareBytes = 16 * 1024 * 1024;
constexpr int kMaxAgain = 1024;

using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;
using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;

struct Memory {
  std::span<const uint8_t> bytes;
  size_t at = 0;
};

// The source stays on the stack of decode_window, which destroys the demux
// before returning, so retain and release have nothing to count.
KirinoSource memory_source(Memory &memory) {
  return {&memory,
          [](void *c) {
            auto &m = *static_cast<Memory *>(c);
            return KirinoSourceInfo{true, true, true, m.bytes.size()};
          },
          [](void *c, uint8_t *out, size_t count) {
            auto &m = *static_cast<Memory *>(c);
            if (m.at >= m.bytes.size())
              return KirinoReadResult{KIRINO_END, 0, uint64_t(m.at)};
            const size_t take = std::min(count, m.bytes.size() - m.at);
            std::memcpy(out, m.bytes.data() + m.at, take);
            KirinoReadResult result{KIRINO_OK, take, uint64_t(m.at)};
            m.at += take;
            return result;
          },
          [](void *c, int64_t offset, KirinoSeekWhence whence) {
            auto &m = *static_cast<Memory *>(c);
            int64_t base = whence == KIRINO_SEEK_SET   ? 0
                           : whence == KIRINO_SEEK_CUR ? int64_t(m.at)
                                                       : int64_t(m.bytes.size());
            const int64_t target = base + offset;
            if (target < 0 || target > int64_t(m.bytes.size()))
              return KirinoSeekResult{KIRINO_INVALID_DATA, -1};
            m.at = size_t(target);
            return KirinoSeekResult{KIRINO_OK, target};
          },
          [](void *) {},
          [](void *) {},
          [](void *) {}};
}

int64_t near_expected(int64_t raw_us, int64_t expected_us) {
  const double cycles = std::round(double(expected_us - raw_us) / kPtsPeriodUs);
  return raw_us + std::llround(cycles * kPtsPeriodUs);
}

// Picks the audio track of audio_pid, or the service's first audio when the
// PMT no longer lists that PID.
std::optional<KirinoTrackID> audio_track(KirinoDemux *demux, uint16_t audio_pid) {
  KirinoCatalog *raw = nullptr;
  if (kirino_demux_catalog(demux, &raw) != KIRINO_OK)
    return std::nullopt;
  Catalog catalog(raw, kirino_catalog_release);
  const auto *view = kirino_catalog_view(catalog.get());
  std::optional<KirinoTrackID> first;
  for (size_t n = 0; n < view->track_count; ++n) {
    const auto &track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_AUDIO || track.service.value != view->selected_service.value ||
        track.transport.kind != KIRINO_TRANSPORT_TS)
      continue;
    if (track.transport.value.ts.pid == audio_pid)
      return track.id;
    if (!first)
      first = track.id;
  }
  return first;
}

struct Range {
  bool seen = false;
  int64_t first_us = 0, last_us = 0;
};

void observe(const KirinoFrameView &view, Range &range, Detector &detector) {
  if (view.kind != KIRINO_MEDIA_AUDIO || !view.pts.valid || view.pts.timescale <= 0 ||
      view.sample_rate <= 0 || view.sample_count <= 0)
    return;
  const int64_t begin = view.pts.value * 1'000'000 / view.pts.timescale;
  const int64_t end = begin + int64_t(view.sample_count) * 1'000'000 / view.sample_rate;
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
  KirinoSource source = memory_source(memory);
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = ts_service_id}};
  // The whole window may be walked over, and it is already in memory.
  config.max_prepare_bytes = std::max<uint64_t>(uint64_t(bytes.size()) * 2, kMinPrepareBytes);
  config.max_recovery_bytes = config.max_prepare_bytes;
  KirinoDemux *raw_demux = nullptr;
  if (kirino_demux_open(&source, &config, &raw_demux) != KIRINO_OK)
    return std::nullopt;
  Demux demux(raw_demux, kirino_demux_destroy);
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
    if (view->track.value != track->value)
      continue;
    const auto *run = kirino_packet_run(packet.get());
    if (!run)
      continue;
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
  std::vector<int64_t> newest_first(256);
  newest_first.resize(detector.anchors(range.last_us, newest_first.data(), newest_first.size()));
  result.silences_us.assign(newest_first.rbegin(), newest_first.rend());
  // A run from the first audio is cut, so its center is later than the real one.
  const auto head = detector.head_silence_end();
  if (head)
    std::erase_if(result.silences_us, [&](int64_t silence) { return silence < *head; });
  for (auto &silence : result.silences_us)
    silence += shift;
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

std::optional<ByteRange> range_around_cut_silence(const ProbeWindow &previous,
                                                  const ProbeWindow &latest, int64_t target) {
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
  if (std::llabs(start + (end - start) / 2 - target) > kGridHitUs)
    return std::nullopt;
  return ByteRange{left->requested.begin, right->requested.end};
}

class Locator {
public:
  Locator(const KirinoCommercialWalkRequest &request, const KirinoCommercialReader &reader)
      : request_(request), reader_(reader),
        anchors_(request.anchors_us, request.anchors_us + request.anchor_count) {
    known_[request.position_us] = double(request.position_byte);
  }

  ProbeOutcome probe(int64_t target) {
    if (target <= request_.position_us)
      return {Kind::located, anchors_};
    if (resolved(target))
      return {Kind::located, all_silences()};
    HeldBytes held;
    double predicted = predict(target);
    bool finishes_silence = false;
    bool tried_join = false;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
      if (predicted >= double(request_.source_length))
        return finish({Kind::ended, {}});
      const uint64_t count_max = window_bytes(attempt == 0 && shorten_next_);
      const double half = double(count_max) / 2;
      const uint64_t offset = predicted > half ? uint64_t(predicted - half) : 0;
      const uint64_t count = std::min(count_max, request_.source_length - offset);
      if (auto stop = fetch(offset, count, held, finishes_silence))
        return finish(*std::move(stop));
      auto window = decode_window(assemble(held, offset, count), request_.ts_service_id,
                                  request_.audio_pid, target);
      if (!window)
        return finish({Kind::unlocated, {}});
      auto &latest =
          decoded_.emplace_back(ProbeWindow{{offset, offset + count}, std::move(*window)});
      const auto *previous = attempt == 0 ? nullptr : &decoded_[decoded_.size() - 2];
      const int64_t middle = latest.middle_us();
      const double middle_byte = latest.requested.middle();
      known_[middle] = middle_byte;
      bool located = resolved(target);
      if (!located && previous && finishes_silence && !tried_join) {
        if (auto range = range_around_cut_silence(*previous, latest, target)) {
          tried_join = true;
          located = recover_silence(held, *range, target, latest.audio);
        }
      }
      if (located) {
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
      if (open_tail) {
        // Starts just before the silence, so the window reaches past its end.
        const double start =
            middle_byte + double(*audio.open_silence_start_us - middle) / 1e6 * rate;
        predicted = start + half_window - kOpenSilenceLeadSeconds * rate;
      } else if (open_head) {
        // Ends just after the silence, so the window starts before its start.
        const double end = middle_byte + double(*audio.open_head_end_us - middle) / 1e6 * rate;
        predicted = end - half_window + kOpenSilenceLeadSeconds * rate;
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
  bool recover_silence(const HeldBytes &held, ByteRange range, int64_t target,
                       WindowResult &audio) const {
    const auto bytes = assemble(held, range.begin, range.size());
    if (bytes.size() != range.size())
      return false;
    const auto joined = decode_window(bytes, request_.ts_service_id, request_.audio_pid, target);
    if (!joined)
      return false;
    const auto before = audio.silences_us.size();
    std::copy_if(joined->silences_us.begin(), joined->silences_us.end(),
                 std::back_inserter(audio.silences_us),
                 [target](int64_t silence) { return std::llabs(silence - target) <= kGridHitUs; });
    return audio.silences_us.size() > before;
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
  // cuts a silence near the target says nothing about that silence.
  bool resolved(int64_t target) const {
    for (const auto &window : decoded_)
      for (int64_t silence : window.audio.silences_us)
        if (std::llabs(silence - target) <= kGridHitUs)
          return true;
    for (const auto &decoded : decoded_) {
      const auto &window = decoded.audio;
      if (window.first_us - kCoverToleranceUs <= target &&
          target <= window.last_us + kCoverToleranceUs && !open_tail_near(window, target) &&
          !open_head_near(window, target))
        return true;
    }
    return false;
  }

  std::vector<int64_t> all_silences() const {
    std::vector<int64_t> out;
    for (const auto &window : decoded_)
      out.insert(out.end(), window.audio.silences_us.begin(), window.audio.silences_us.end());
    std::sort(out.begin(), out.end());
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
  std::vector<int64_t> anchors_;
  std::map<int64_t, double> known_; // Located (time, byte) points.
  std::vector<ProbeWindow> decoded_;
  uint32_t reads_ = 0;
  uint64_t bytes_ = 0;
  uint64_t furthest_ = 0;
  bool shorten_next_ = false;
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
  const auto walked = walk_grid(
      std::span<const int64_t>(request.anchors_us, request.anchor_count), request.position_us,
      [&](int64_t target) { return locator.probe(target); }, options);
  result = {};
  result.reason = c_reason(walked.reason);
  result.reads = locator.reads();
  result.bytes = locator.bytes();
  if (walked.end_us) {
    result.has_end = true;
    result.end_us = *walked.end_us;
    if (auto byte = locator.byte_at(*walked.end_us)) {
      result.has_end_byte = true;
      result.end_byte = *byte;
    }
  }
}
} // namespace kirino::commercial
