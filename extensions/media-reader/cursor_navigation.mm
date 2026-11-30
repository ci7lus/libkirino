// SPDX-License-Identifier: MPL-2.0
#include "cursor_navigation.h"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <limits>
#include <numeric>

namespace kirino::media_reader {
bool valid_cursor_time(CMTime time) {
  return CMTIME_IS_NUMERIC(time) && time.timescale > 0 && time.epoch == 0;
}

NSError *cursor_error(MEError code, NSString *reason) {
  return [NSError
      errorWithDomain:MediaExtensionErrorDomain
                 code:code
             userInfo:reason ? @{@"io.github.ci7lus.libkirino.media-reader.reason" : reason} : nil];
}

namespace {
using Window = std::shared_ptr<const RecordingWindow>;

constexpr uint64_t mib = 1024 * 1024;
constexpr uint64_t ts_replay_preroll = 128 * 1024;
constexpr uint64_t high_rate_bytes_per_second = 8 * mib;
constexpr long double backward_byte_seek_lead = 0.65L;

struct TSPrerollSearch {
  uint64_t minimum = 0, maximum = ts_replay_preroll;

  std::optional<uint64_t> next(uint64_t used, bool starts_late) {
    if (starts_late)
      minimum = used + 1;
    else if (used)
      maximum = used - 1;
    else
      minimum = maximum + 1;
    return minimum <= maximum ? std::optional(std::midpoint(minimum, maximum)) : std::nullopt;
  }
};

NSError *limit() { return cursor_error(MEErrorInternalFailure, @"limit"); }

bool retry_acquisition(ReadOperation &operation, NSError *error) {
  if (operation.error() || !operation.remaining_read_bytes())
    return false;
  NSString *reason = error.userInfo[@"io.github.ci7lus.libkirino.media-reader.reason"];
  return [reason isEqualToString:@"invalid-data"] || [reason isEqualToString:@"unsupported"] ||
         [reason isEqualToString:@"end-of-stream"] || [reason isEqualToString:@"limit"];
}

size_t gop_replay_limit(ReadOperation &operation) {
  const auto budget = std::min(operation.remaining_read_bytes(), size_t(max_recording_read_bytes));
  return budget - std::min(budget, size_t(mib));
}

struct Target {
  __int128 numerator;
  int64_t denominator;

  explicit Target(CMTime time) : numerator(time.value), denominator(time.timescale) {}

  Target(CMTime time, CMTime delta)
      : numerator(__int128(time.value) * delta.timescale + __int128(delta.value) * time.timescale),
        denominator(int64_t(time.timescale) * delta.timescale) {}

  std::strong_ordering compare(CMTime time, int64_t extra_ticks = 0) const {
    return numerator * time.timescale <=> (__int128(time.value) + extra_ticks) * denominator;
  }

  long double seconds() const { return static_cast<long double>(numerator) / denominator; }

  CMTime ceil_to_microseconds() const {
    constexpr int32_t scale = 1000000;
    constexpr __int128 limit = 10000000000LL * __int128(scale);
    const auto scaled = numerator * scale;
    const auto ticks = scaled / denominator + (scaled % denominator > 0);
    return CMTimeMake(int64_t(std::clamp(ticks, -limit, limit)), scale);
  }
};

struct Bounds {
  size_t begin, end;
  CMTime right;
};

size_t order_index(const Track &track, size_t decode, bool presentation) {
  return presentation ? track.presentation_index(decode) : decode;
}

CMTime time_at(const Track &track, size_t ordered, bool presentation) {
  return track.timestamp(track.decode_index(ordered, presentation), presentation);
}

size_t bound(const Track &track, const Target &target, bool presentation, bool upper, size_t lo,
             size_t hi) {
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const auto order = target.compare(time_at(track, mid, presentation));
    if (order < 0 || (!upper && order == 0))
      hi = mid;
    else
      lo = mid + 1;
  }
  return lo;
}

Bounds bounds(const RecordingWindow &window, TrackKind kind, bool presentation) {
  const auto &track = window.recording->track(kind);
  size_t begin = 0, end = track.sample_count();
  if (!window.begins_recording) {
    if (track.samples().front().decode_preroll)
      begin = track.samples().front().sample_count();
    else if (presentation)
      begin = bound(track, Target(track.samples().front().presentation), true, false, 0, end);
    else
      begin = track.first_contiguous_decode_index();
  }
  if (track.is_pcm() && !window.ends_recording) {
    // Only a following block (or a proven tail) settles the last PCM
    // frame when the two blocks' original timestamps overlap.
    end = track.samples().back().first_index();
    return {begin, end, track.timestamp(end, presentation)};
  }
  auto right = time_at(track, end - 1, presentation);
  if (!window.ends_recording && presentation) {
    // A later AU in the same timeline has PTS at or after its DTS.
    if (std::ranges::any_of(track.samples(), [](const Sample &sample) {
          return CMTimeCompare(sample.presentation, sample.decode) < 0;
        }))
      return {0, 0, kCMTimeInvalid};
    right = track.timestamp(track.sample_count() - 1, false);
    end = bound(track, Target(right), true, false, begin, end);
  }
  return {begin, end, right};
}

CursorMove local_seek(const Window &window, TrackKind kind, const Target &target,
                      bool presentation) {
  const auto &track = window->recording->track(kind);
  const auto range = bounds(*window, kind, presentation);
  if (range.begin >= range.end)
    return {};
  const auto first = time_at(track, range.begin, presentation);
  if (!window->begins_recording && target.compare(first) < 0)
    return {};
  if (!window->ends_recording && target.compare(range.right) >= 0)
    return {};
  const auto after = bound(track, target, presentation, true, range.begin, range.end);
  const auto index =
      track.decode_index(after == range.begin ? range.begin : after - 1, presentation);
  const auto last = track.decode_index(range.end - 1, presentation);
  const auto duration = track.sample_duration(last);
  const bool pinned = target.compare(first) < 0 ||
                      (window->ends_recording && valid_cursor_time(duration) &&
                       target.compare(track.timestamp(last, presentation), duration.value) > 0);
  return {{window, index}, nil, 0, pinned};
}

struct ByteEstimate {
  uint64_t offset;
  long double rate;
};

bool prefer_byte_seek(ReadOperation &operation, const RecordingWindow &head,
                      ByteEstimate estimate) {
  // FFmpeg's timestamp search can spend most of the I/O allowance on a
  // high-rate TS or look for a PID that disappeared. Use nearby positions.
  return head.identity->outer == KIRINO_OUTER_TLV || operation.prefer_ts_byte_seek() ||
         estimate.rate >= 4 * mib;
}

bool prefer_ts_gop_replay(const RecordingIdentity &identity) {
  const auto &video = identity.tracks[0];
  return video.ts_pid && (video.codec == KIRINO_CODEC_H264 || video.codec == KIRINO_CODEC_HEVC);
}

bool supports_pcm_prefetch(const RecordingIdentity &identity) {
  return identity.outer == KIRINO_OUTER_TLV || identity.ts_hevc_pid.has_value();
}

bool high_rate_pcm(const RecordingWindow &window, TrackKind kind, ByteEstimate estimate) {
  return kind == TrackKind::audio && supports_pcm_prefetch(*window.identity) &&
         estimate.rate >= high_rate_bytes_per_second;
}

long double anchor_time(const RecordingAnchor &point) { return Target(point.decode).seconds(); }

long double byte_rate(std::span<const RecordingAnchor> points) {
  if (points.size() < 2)
    return 0;
  const auto seconds = anchor_time(points.back()) - anchor_time(points.front());
  return seconds >= 0.10L ? (points.back().offset - points.front().offset) / seconds : 0;
}

ByteEstimate estimate_byte(ReadOperation &operation, const RecordingWindow &head, TrackKind kind,
                           long double time) {
  const bool mmt = head.identity->outer == KIRINO_OUTER_TLV;
  const auto audio = operation.anchors(TrackKind::audio);
  auto points = operation.anchors(kind);
  if (points.size() < 2)
    points = operation.anchors(TrackKind::video);

  const auto after = std::ranges::lower_bound(points, time, {}, anchor_time);
  long double rate = 0;
  if (after != points.begin() && after != points.end())
    rate = byte_rate(std::span(std::prev(after), after + 1));
  if (!rate && mmt && byte_rate(audio) > 0)
    rate = byte_rate(audio);
  if (!rate)
    rate = byte_rate(points);
  if (!rate)
    rate = mmt ? 12 * mib : mib;
  rate = std::clamp(rate, 16384.0L, 64.0L * mib);

  const auto nearest = after != points.begin() ? std::prev(after) : after;
  const auto position = nearest != points.end()
                            ? nearest->offset + (time - anchor_time(*nearest)) * rate
                            : time * rate;
  return {uint64_t(std::clamp(position, 0.0L, static_cast<long double>(head.identity->length - 1))),
          rate};
}

WindowLoad tail_window(ReadOperation &operation, const Window &head) {
  for (const auto &weak : operation.windows())
    if (auto window = weak.lock(); window && window->ends_recording)
      return {std::move(window), nil};

  const auto &identity = *head->identity;
  const bool mmt = identity.outer == KIRINO_OUTER_TLV;
  const auto seconds = identity.adts_restart ? 2.6L : 1.4L;
  auto bytes =
      mmt ? 4 * mib
          : uint64_t(std::clamp(estimate_byte(operation, *head, TrackKind::video, 0).rate * seconds,
                                128.0L * 1024, 4.0L * mib));
  const auto read_tail = [&](uint64_t span) {
    return operation.load({.byte_offset = identity.length - std::min(span, identity.length),
                           .read_through_end = true});
  };
  if (identity.ts_hevc_pid) {
    uint64_t too_short = 0;
    std::optional<uint64_t> too_long;
    bytes = std::min(bytes, identity.length);
    for (;;) {
      auto tail = read_tail(bytes);
      if (tail.window || !retry_acquisition(operation, tail.error))
        return tail;
      NSString *reason = tail.error.userInfo[@"io.github.ci7lus.libkirino.media-reader.reason"];
      // A short suffix can miss the last access point. A long suffix can
      // exhaust the AU window before EOF. Keep both bounds for the next read.
      if ([reason isEqualToString:@"invalid-data"] || [reason isEqualToString:@"unsupported"])
        too_short = bytes;
      else if ([reason isEqualToString:@"limit"])
        too_long = bytes;
      else
        return tail;
      const auto next = too_long ? std::midpoint(too_short, *too_long)
                                 : bytes + std::min(bytes, identity.length - bytes);
      if (next <= too_short || next == bytes)
        return tail;
      bytes = next;
    }
  }
  auto result = read_tail(bytes);
  if (result.window || !retry_acquisition(operation, result.error))
    return result;
  NSString *reason = result.error.userInfo[@"io.github.ci7lus.libkirino.media-reader.reason"];
  if ((mmt && ![reason isEqualToString:@"limit"]) ||
      (identity.adts_restart && [reason isEqualToString:@"unsupported"]))
    bytes *= 2;
  else if (!mmt && [reason isEqualToString:@"limit"] && bytes > 128 * 1024)
    bytes /= 2;
  else
    return result;
  return read_tail(bytes);
}

WindowRequest request_at(ReadOperation &operation, const RecordingWindow &head, TrackKind kind,
                         bool presentation, const Target &requested, long double lead,
                         std::optional<uint64_t> observed = {}) {
  const auto time = requested.seconds();
  const auto estimate = estimate_byte(operation, head, kind, time);
  // The builder may stop early if the first sample is past this hint. Do
  // not round the hint below the sample that the cursor already observed.
  const WindowTarget target{requested.ceil_to_microseconds(), kind, presentation};
  if (!observed && !prefer_byte_seek(operation, head, estimate)) {
    if (kind == TrackKind::audio && head.identity->adts_restart && time <= lead)
      return {.target = target};
    return {.presentation_time =
                CMTimeMakeWithSeconds(double(std::clamp(time - lead, 0.0L, 1.0e10L)), 1000000),
            .target = target};
  }
  const auto byte = std::clamp(static_cast<long double>(observed.value_or(estimate.offset)) -
                                   lead * estimate.rate,
                               0.0L, static_cast<long double>(head.identity->length - 1));
  WindowRequest request{.byte_offset = uint64_t(byte), .target = target};
  if (observed && high_rate_pcm(head, kind, estimate)) {
    request.byte_preroll = 0;
    request.target->stop_at_pcm_target = true;
  } else if (observed && kind == TrackKind::audio && head.identity->outer == KIRINO_OUTER_TLV) {
    // A fixed byte lead can fill the AU window in low-bitrate scenes.
    request.byte_preroll = uint64_t(std::clamp(estimate.rate * 0.45L, 128.0L * 1024, 4.0L * mib));
  }
  return request;
}

CursorMove seek(ReadOperation &operation, TrackKind kind, const Target &target, bool presentation,
                const std::optional<WindowRequest> &known_position = {},
                bool include_next_video_sample = false) {
  const auto head = operation.head();
  if (!head.window)
    return {{}, head.error};
  if (auto found = local_seek(head.window, kind, target, presentation); found.position.window)
    return found;
  for (const auto &weak : operation.windows())
    if (auto window = weak.lock(); window && window != head.window)
      if (auto found = local_seek(window, kind, target, presentation); found.position.window)
        return found;

  const auto time = target.seconds();
  const auto &identity = *head.window->identity;
  const bool adts_restart = kind == TrackKind::audio && identity.adts_restart.has_value();
  const auto estimated = estimate_byte(operation, *head.window, kind, time);
  const bool byte_seek = prefer_byte_seek(operation, *head.window, estimated);
  if (known_position && (byte_seek || prefer_ts_gop_replay(identity))) {
    auto request = *known_position;
    if (include_next_video_sample && identity.ts_hevc_pid && request.target &&
        !request.target->stop_at_video_target) {
      request.target->gop_read_limit = gop_replay_limit(operation);
    }
    auto replay = operation.load(request);
    if (replay.window) {
      if (auto found = local_seek(replay.window, kind, target, presentation); found.position.window)
        return found;
    } else if (!retry_acquisition(operation, replay.error)) {
      return {{}, replay.error};
    }
  }
  if (time > 0 && estimated.offset >= identity.length - 1) {
    auto tail = tail_window(operation, head.window);
    if (!tail.window && !retry_acquisition(operation, tail.error))
      return {{}, tail.error};
    if (tail.window)
      if (auto found = local_seek(tail.window, kind, target, presentation); found.position.window)
        return found;
  }

  // TS timestamp acquisition can start at the next access point. Include
  // a preceding GOP and read until the requested picture is settled.
  const bool ts_video = kind == TrackKind::video && prefer_ts_gop_replay(identity);
  long double lead = byte_seek ? 0.42L : ts_video ? 3.1L : 0.85L;
  NSError *failure = nil;
  std::optional<uint64_t> retry_offset, retry_preroll;
  std::optional<uint64_t> forward_replay_offset;
  TSPrerollSearch replay_preroll;
  for (int attempt = 0; attempt < 3 || retry_offset; ++attempt) {
    auto request = request_at(operation, *head.window, kind, presentation, target, lead);
    if (retry_offset) {
      request.byte_offset = retry_offset;
      request.presentation_time.reset();
      request.byte_preroll = retry_preroll;
      retry_offset.reset();
      retry_preroll.reset();
    }
    if (ts_video && request.presentation_time && request.presentation_time->value == 0) {
      request.presentation_time.reset();
      request.byte_offset = 0;
    }
    const bool positioned_by_byte = request.byte_offset.has_value();
    request.target->include_next_video_sample = include_next_video_sample;
    if (include_next_video_sample && identity.ts_hevc_pid) {
      request.target->gop_read_limit = gop_replay_limit(operation);
    }
    request.target->stop_at_video_target =
        positioned_by_byte ? kind == TrackKind::video && attempt > 0 : ts_video;
    if (kind == TrackKind::audio)
      request.target->pcm_through = request.target->time;
    auto window = operation.load(request);
    if (!window.window) {
      if (!retry_acquisition(operation, window.error))
        return {{}, window.error};
      failure = window.error;
      if (!positioned_by_byte && operation.prefer_ts_byte_seek())
        lead = 0.42L;
      else
        lead += adts_restart ? 1.0L : 0.65L;
      continue;
    }
    failure = nil;
    if (auto found = local_seek(window.window, kind, target, presentation); found.position.window)
      return found;
    const auto &track = window.window->recording->track(kind);
    const auto range = bounds(*window.window, kind, presentation);
    const auto first_time = range.begin < range.end ? time_at(track, range.begin, presentation)
                                                    : track.timestamp(0, presentation);
    const Target first(first_time);
    const bool starts_late = target.compare(first_time) < 0;
    // Keep enough preceding TS data to reacquire the program tables, but
    // not so much low-rate audio that it fills the AU window before the GOP.
    if (forward_replay_offset && request.byte_offset == forward_replay_offset &&
        request.byte_preroll) {
      if (auto next = replay_preroll.next(*request.byte_preroll, starts_late)) {
        retry_offset = forward_replay_offset;
        retry_preroll = next;
      }
    }
    if (starts_late) {
      // A timestamp seek can repeatedly land on the same access point.
      // Reacquire the preceding GOP within the TS recovery allowance.
      if (attempt < 2 && ts_video && !positioned_by_byte &&
          track.samples().front().source_offset >= 0) {
        const auto offset = uint64_t(track.samples().front().source_offset);
        if (attempt > 0 || operation.remaining_read_bytes() < operation.bytes_read())
          retry_offset = offset;
        else
          lead += 3.0L;
      }
      if (kind == TrackKind::video && identity.outer == KIRINO_OUTER_TLV &&
          estimated.rate >= high_rate_bytes_per_second)
        operation.extend_read_budget();
      lead += std::clamp(first.seconds() - time + 0.2L, adts_restart ? 1.0L : 0.4L, 3.0L);
    } else {
      if (ts_video) {
        // Replay even the first access point: a time seek may spend much
        // of the sample allowance on audio preceding that GOP. Continue
        // at advancing access points; each point's preroll search is bounded
        // above and all reads share the operation's existing I/O budget.
        const auto samples = track.samples();
        const auto key = std::find_if(samples.rbegin(), samples.rend(), [&](const Sample &picture) {
          return (picture.random_access || picture.partial_sync) && picture.source_offset >= 0 &&
                 target.compare(picture.presentation) >= 0;
        });
        if (key != samples.rend() &&
            (!forward_replay_offset || uint64_t(key->source_offset) > *forward_replay_offset)) {
          retry_offset = uint64_t(key->source_offset);
          forward_replay_offset = retry_offset;
          replay_preroll = {};
          retry_preroll = ts_replay_preroll;
        }
      }
      lead = std::max(positioned_by_byte ? -0.45L : 0.0L, lead - 0.4L);
    }
  }
  return {{}, failure ?: limit()};
}

bool equal_position(const Track &a, size_t x, const Track &b, size_t y) {
  const auto &p = a.sample_block(x), &q = b.sample_block(y);
  if (valid_cursor_time(p.duration) && valid_cursor_time(q.duration) &&
      CMTimeCompare(p.duration, q.duration) != 0)
    return false;
  // Independent AAC decoders can synthesize different noise for the same AU.
  // Use the encoded source, exact PCM phase and output format to match it.
  const bool same_content = p.source_audio_digest && q.source_audio_digest
                                ? p.source_audio_digest == q.source_audio_digest
                                : std::ranges::equal(p.bytes(), q.bytes());
  return (p.source_offset < 0 || q.source_offset < 0 || p.source_offset == q.source_offset) &&
         (!p.source_end || !q.source_end || p.source_end == q.source_end) &&
         p.sample_count() == q.sample_count() && x - p.first_index() == y - q.first_index() &&
         CMTimeCompare(a.timestamp(x, true), b.timestamp(y, true)) == 0 &&
         CMTimeCompare(a.timestamp(x, false), b.timestamp(y, false)) == 0 &&
         CMFormatDescriptionEqual(a.sample_format(x), b.sample_format(y)) && same_content;
}

bool begins_with_ts_access_point(const CursorPosition &position) {
  if (position.index != 0 || !prefer_ts_gop_replay(*position.window->identity))
    return false;
  const auto &first = position.track(TrackKind::video).samples().front();
  return (first.random_access || first.partial_sync) && first.source_offset >= 0;
}

std::optional<WindowRequest> replay_video_position(const CursorPosition &position, bool forward,
                                                   bool needs_overlap = false) {
  const auto &track = position.track(TrackKind::video);
  const auto time = track.timestamp(position.index, true);
  const auto samples = track.samples().first(position.index + 1);
  const bool verify_following_au = needs_overlap && begins_with_ts_access_point(position);
  const bool can_start_at_position = forward && (!needs_overlap || verify_following_au);
  const auto has_access_point = [](const Sample &sample) {
    return (sample.random_access || sample.partial_sync) && sample.source_offset >= 0;
  };
  // A CRA can precede its leading pictures in decode order while following
  // them in presentation order. Replay from the preceding GOP for those pictures.
  const auto access = std::find_if(samples.rbegin(), samples.rend(), [&](const Sample &sample) {
    const auto order = CMTimeCompare(sample.presentation, time);
    return has_access_point(sample) && (order < 0 || (can_start_at_position && order == 0));
  });
  if (access == samples.rend())
    return {};
  WindowRequest request{.byte_offset = uint64_t(access->source_offset),
                        .target = WindowTarget{.time = time,
                                               .track = TrackKind::video,
                                               .presentation = true,
                                               .include_next_video_sample = forward,
                                               .stop_at_video_target = verify_following_au}};
  // Reopen near the known access point. A full byte preroll at a low
  // bitrate can exhaust the AU limit before the cursor reaches this GOP.
  if (prefer_ts_gop_replay(*position.window->identity))
    request.byte_preroll = ts_replay_preroll;
  if (position.window->identity->outer == KIRINO_OUTER_TLV) {
    // Keep a preceding GOP for recovery. Its observed byte distance can be
    // much smaller than the demuxer's default pre-roll in a low-rate scene.
    const auto preroll_time = CMTimeSubtract(access->decode, CMTimeMake(1, 1));
    const auto earlier = std::find_if(std::next(access), samples.rend(), [&](const Sample &sample) {
      return has_access_point(sample) && sample.source_offset < access->source_offset &&
             CMTimeCompare(sample.decode, preroll_time) <= 0;
    });
    if (earlier != samples.rend())
      request.byte_preroll = uint64_t(access->source_offset - earlier->source_offset);
  }
  return request;
}

std::optional<size_t> map_position(const CursorPosition &from, const Window &to, TrackKind kind) {
  if (from.window == to)
    return from.index;
  const auto &old = from.track(kind), &track = to->recording->track(kind);
  const auto timestamp = old.timestamp(from.index, true);
  const auto ordered = bound(track, Target(timestamp), true, false, 0, track.sample_count());
  if (ordered >= track.sample_count())
    return {};
  const auto decode = track.decode_index(ordered, true);
  return equal_position(old, from.index, track, decode) ? std::optional(decode) : std::nullopt;
}

std::array<uint8_t, 32> sample_digest(const Sample &sample) {
  if (sample.source_audio_digest)
    return *sample.source_audio_digest;
  std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest;
  CC_SHA256(sample.bytes().data(), CC_LONG(sample.bytes().size()), digest.data());
  return digest;
}

std::optional<size_t> map_bookmark(const CursorBookmark &from, const Window &to, TrackKind kind) {
  if (from.window.lock() == to)
    return from.index;
  const auto &track = to->recording->track(kind);
  const auto ordered =
      bound(track, Target(from.presentation), true, false, 0, track.sample_count());
  if (ordered == track.sample_count())
    return {};
  const auto index = track.decode_index(ordered, true);
  const auto &block = track.sample_block(index);
  const auto duration = track.sample_duration(index);
  if (CMTimeCompare(from.presentation, track.timestamp(index, true)) != 0 ||
      CMTimeCompare(from.decode, track.timestamp(index, false)) != 0 ||
      (valid_cursor_time(from.duration) && valid_cursor_time(duration) &&
       CMTimeCompare(from.duration, duration) != 0) ||
      (from.source_offset >= 0 && block.source_offset >= 0 &&
       from.source_offset != block.source_offset) ||
      (from.source_end && block.source_end && from.source_end != block.source_end) ||
      from.block_count != block.sample_count() || from.block_index != index - block.first_index() ||
      !CMFormatDescriptionEqual((__bridge CMFormatDescriptionRef)from.format,
                                track.sample_format(index)) ||
      from.uses_encoded_audio != block.source_audio_digest.has_value() ||
      from.digest != sample_digest(block))
    return {};
  return index;
}

CursorMove resolve_cursor(ReadOperation &operation, TrackKind kind, const CursorBookmark &bookmark,
                          int64_t step_count = 0, bool presentation = false,
                          CMTime audio_end = kCMTimeInvalid) {
  if (auto window = bookmark.window.lock()) {
    operation.touch(window);
    return {{std::move(window), bookmark.index}};
  }
  for (const auto &weak : operation.windows())
    if (auto window = weak.lock())
      if (const auto index = map_bookmark(bookmark, window, kind)) {
        operation.touch(window);
        return {{std::move(window), *index}};
      }
  if (kind == TrackKind::audio && bookmark.source_offset >= 0) {
    const auto head = operation.head();
    if (!head.window)
      return {{}, head.error};
    const Target target(bookmark.decode);
    auto request = request_at(operation, *head.window, kind, false, target, 0.45L,
                              uint64_t(bookmark.source_offset));
    if (request.target->stop_at_pcm_target) {
      // A bookmark can outlive the window used for a larger, earlier request.
      request.target->pcm_through = bookmark.decode;
      if (head.window->identity->outer == KIRINO_OUTER_TLV && valid_cursor_time(audio_end) &&
          CMTimeCompare(audio_end, bookmark.decode) > 0)
        request.target->pcm_through = audio_end;
      if (step_count > 0)
        request.target->pcm_frames = PCMFrameTarget{bookmark.source_offset, bookmark.block_decode,
                                                    bookmark.block_index, uint64_t(step_count)};
      auto replay = operation.load(std::move(request));
      if (replay.window) {
        if (const auto index = map_bookmark(bookmark, replay.window, kind))
          return {{std::move(replay.window), *index}};
      } else if (!retry_acquisition(operation, replay.error)) {
        return {{}, replay.error};
      }
    }
  }
  auto request = bookmark.replay;
  if (kind == TrackKind::video && step_count && request.byte_offset && !request.read_through_end) {
    const auto time = presentation ? bookmark.presentation : bookmark.decode;
    if (step_count > 0) {
      // A forward step at the old window's edge needs the successor in this read.
      request.target = WindowTarget{time, kind, presentation, true};
    } else if (bookmark.source_offset >= 0) {
      const auto head = operation.head();
      if (!head.window)
        return {{}, head.error};
      if (head.window->identity->outer == KIRINO_OUTER_TLV) {
        const auto earlier = request_at(operation, *head.window, kind, presentation, Target(time),
                                        backward_byte_seek_lead, uint64_t(bookmark.source_offset));
        // Include a preceding GOP in the replay of the saved sample.
        request.byte_offset = std::min(*request.byte_offset, *earlier.byte_offset);
        request.target = earlier.target;
        request.target->stop_at_video_target = true;
      }
    }
  }
  auto replay = operation.load(std::move(request));
  if (!replay.window)
    return {{}, replay.error};
  if (const auto index = map_bookmark(bookmark, replay.window, kind))
    return {{std::move(replay.window), *index}};
  return {{}, limit()};
}

bool overlapping(const CursorPosition &edge, const CursorPosition &mapped, TrackKind kind,
                 bool presentation, bool forward) {
  const auto &a = edge.track(kind), &b = mapped.track(kind);
  const auto &sample = a.sample_block(edge.index);
  const auto x = order_index(a, edge.index, presentation);
  const auto y = order_index(b, mapped.index, presentation);
  const auto ar = bounds(*edge.window, kind, presentation),
             br = bounds(*mapped.window, kind, presentation);
  if (x < ar.begin || x >= ar.end || y < br.begin || y >= br.end)
    return false;
  const auto shift = sample.sample_count() > 1
                         ? (forward ? edge.index - sample.first_index() + 1
                                    : sample.first_index() + sample.sample_count() - edge.index)
                         : size_t(1);
  if (forward && shift <= std::min(x - ar.begin, y - br.begin))
    return equal_position(a, a.decode_index(x - shift, presentation), b,
                          b.decode_index(y - shift, presentation));
  if (!forward && shift < std::min(ar.end - x, br.end - y))
    return equal_position(a, a.decode_index(x + shift, presentation), b,
                          b.decode_index(y + shift, presentation));
  if (forward && kind == TrackKind::video) {
    // A short window can expose only its opening sync sample in presentation
    // order. Verify the following decoded AU in both windows to prove overlap.
    return presentation && begins_with_ts_access_point(edge) &&
           sample.source_offset == b.sample_block(mapped.index).source_offset &&
           a.sample_count() > 1 && mapped.index + 1 < b.sample_count() &&
           equal_position(a, 1, b, mapped.index + 1);
  }
  return sample.source_offset >= 0 &&
         b.sample_block(mapped.index).source_offset == sample.source_offset;
}

CursorPosition adjacent_in_window(const Window &window, const CursorPosition &edge, TrackKind kind,
                                  bool presentation, bool forward) {
  if (window == edge.window)
    return {};
  const auto index = map_position(edge, window, kind);
  if (!index)
    return {};
  CursorPosition mapped{window, *index};
  const auto &track = mapped.track(kind);
  const auto range = bounds(*window, kind, presentation);
  const auto at = order_index(track, mapped.index, presentation);
  const bool extends = forward ? at + 1 < range.end || window->ends_recording
                               : at > range.begin || window->begins_recording;
  return extends && overlapping(edge, mapped, kind, presentation, forward) ? mapped
                                                                           : CursorPosition{};
}

CursorPosition cached_adjacent(ReadOperation &operation, const CursorPosition &edge, TrackKind kind,
                               bool presentation, bool forward) {
  for (const auto &weak : operation.windows())
    if (auto window = weak.lock())
      if (auto mapped = adjacent_in_window(window, edge, kind, presentation, forward);
          mapped.window) {
        operation.touch(window);
        return mapped;
      }
  return {};
}

CursorPosition next_cached_pcm(ReadOperation &operation, const CursorPosition &edge,
                               CMTime through) {
  if (!valid_cursor_time(through))
    return {};
  constexpr auto kind = TrackKind::audio;
  const auto current = edge.track(kind).timestamp(edge.index, false);
  CursorPosition next;
  for (const auto &weak : operation.windows()) {
    auto window = weak.lock();
    if (!window || window == edge.window)
      continue;
    const auto range = bounds(*window, kind, false);
    if (range.begin + 1 >= range.end)
      continue;
    const auto start = window->recording->track(kind).timestamp(range.begin, false);
    if (CMTimeCompare(current, start) < 0 && CMTimeCompare(start, through) < 0) {
      through = start;
      next = {std::move(window), range.begin};
    }
  }
  return next;
}

CursorMove adjacent(ReadOperation &operation, TrackKind kind, const CursorPosition &edge,
                    bool presentation, bool forward, CMTime pcm_through = kCMTimeInvalid,
                    uint64_t pcm_advance = 0) {
  if (auto cached = cached_adjacent(operation, edge, kind, presentation, forward); cached.window)
    return {std::move(cached)};
  auto head = operation.head();
  if (!head.window)
    return {{}, head.error};
  const Target target(edge.track(kind).timestamp(edge.index, presentation));
  const auto time = target.seconds();
  const auto estimate = estimate_byte(operation, *head.window, kind, time);
  const bool byte_seek = prefer_byte_seek(operation, *head.window, estimate);
  const auto &edge_sample = edge.track(kind).sample_block(edge.index);
  if (kind == TrackKind::video && !forward && prefer_ts_gop_replay(*head.window->identity)) {
    const auto time = edge.track(kind).timestamp(edge.index, presentation);
    const Target before(time, CMTimeMake(-1, time.timescale));
    auto previous = seek(operation, kind, before, presentation, {}, true);
    if (previous.position.window) {
      if (auto mapped =
              adjacent_in_window(previous.position.window, edge, kind, presentation, false);
          mapped.window)
        return {std::move(mapped)};
    } else if (!retry_acquisition(operation, previous.error)) {
      return previous;
    }
  }
  std::optional<WindowRequest> replay_request;
  if (kind == TrackKind::video && forward &&
      (prefer_ts_gop_replay(*head.window->identity) ||
       (presentation && (byte_seek || edge_sample.random_access || edge_sample.partial_sync)))) {
    replay_request = replay_video_position(edge, forward, /*needs_overlap=*/true);
  } else if (kind == TrackKind::audio && forward && edge_sample.source_offset < 0 &&
             head.window->identity->ts_hevc_pid && valid_cursor_time(pcm_through)) {
    // An AAC frame inside a PES can lack a byte position. Use a nearby
    // picture from the same multiplex, then verify the PCM overlap below.
    const auto pictures = edge.track(TrackKind::video).samples();
    const auto prior = std::find_if(pictures.rbegin(), pictures.rend(), [&](const Sample &picture) {
      return picture.source_offset >= 0 && CMTimeCompare(picture.decode, edge_sample.decode) <= 0;
    });
    if (prior != pictures.rend())
      replay_request = WindowRequest{.byte_offset = uint64_t(prior->source_offset),
                                     .target = WindowTarget{.time = target.ceil_to_microseconds(),
                                                            .track = kind,
                                                            .presentation = presentation,
                                                            .pcm_through = pcm_through,
                                                            .stop_at_pcm_target = true},
                                     .byte_preroll = ts_replay_preroll};
  }
  while (replay_request) {
    if (kind == TrackKind::video && head.window->identity->ts_hevc_pid &&
        !replay_request->target->stop_at_video_target) {
      replay_request->target->gop_read_limit = gop_replay_limit(operation);
    }
    auto replay = operation.load(*replay_request);
    if (replay.window) {
      if (auto mapped = adjacent_in_window(replay.window, edge, kind, presentation, forward);
          mapped.window)
        return {std::move(mapped)};
    } else if (!retry_acquisition(operation, replay.error)) {
      return {{}, replay.error};
    }
    if (kind != TrackKind::video || !prefer_ts_gop_replay(*head.window->identity) ||
        !replay_request->byte_preroll.value_or(0))
      break;
    // The preroll can start at an earlier GOP and fill the window before
    // reaching the edge. Retry at the observed access point itself.
    replay_request->byte_preroll = 0;
  }
  const auto offset = edge_sample.source_offset;
  const auto observed = offset >= 0 ? std::optional(uint64_t(offset)) : std::nullopt;
  const auto video_lead =
      kind == TrackKind::video && !edge.window->begins_recording ? 0.70L : 0.22L;
  const bool adts_restart =
      kind == TrackKind::audio && head.window->identity->adts_restart.has_value();
  const bool high_rate = observed && high_rate_pcm(*head.window, kind, estimate);
  const auto forward_leads =
      high_rate ? std::array{0.45L, 0.65L, 0.95L} : std::array{video_lead, 0.45L, 0.95L};
  const bool reuse_pcm =
      forward && high_rate && pcm_advance && valid_cursor_time(pcm_through) &&
      (head.window->identity->outer == KIRINO_OUTER_TLV ||
       (Target(pcm_through).seconds() - time + forward_leads.front()) * estimate.rate >
           operation.remaining_read_bytes());
  const auto cached_pcm =
      reuse_pcm ? next_cached_pcm(operation, edge, pcm_through) : CursorPosition{};
  const std::array leads =
      adts_restart && !byte_seek ? std::array{2.1L, 3.1L, 1.1L}
      : byte_seek ? (forward ? forward_leads : std::array{backward_byte_seek_lead, 0.95L, 0.35L})
                  : (forward ? std::array{0.65L, 0.30L, 1.05L} : std::array{1.1L, 1.5L, 0.65L});
  for (const auto lead : leads) {
    auto request =
        request_at(operation, *head.window, kind, presentation, target, lead,
                   prefer_byte_seek(operation, *head.window, estimate) ? observed : std::nullopt);
    if (forward) {
      if (kind == TrackKind::video)
        request.target->include_next_video_sample = presentation;
      else {
        const bool stop_for_cache = request.target->stop_at_pcm_target && cached_pcm.window;
        request.target->pcm_through =
            stop_for_cache ? cached_pcm.track(kind).timestamp(cached_pcm.index, false)
                           : pcm_through;
        if (pcm_advance && request.target->stop_at_pcm_target && !stop_for_cache)
          request.target->pcm_frames = PCMFrameTarget{
              offset, edge_sample.decode, edge.index - edge_sample.first_index(), pcm_advance};
      }
    }
    auto candidate = operation.load(request);
    if (!candidate.window) {
      if (!retry_acquisition(operation, candidate.error))
        return {{}, candidate.error};
      continue;
    }
    if (auto mapped = adjacent_in_window(candidate.window, edge, kind, presentation, forward);
        mapped.window)
      return {std::move(mapped)};
  }
  // A TS time seek can start at the next GOP and miss the known edge.
  if (!byte_seek && kind == TrackKind::video && observed) {
    auto candidate = operation.load(request_at(operation, *head.window, kind, presentation, target,
                                               forward ? video_lead : 0.65L, observed));
    if (candidate.window) {
      if (auto mapped = adjacent_in_window(candidate.window, edge, kind, presentation, forward);
          mapped.window)
        return {std::move(mapped)};
    } else if (!retry_acquisition(operation, candidate.error)) {
      return {{}, candidate.error};
    }
  }
  if (forward) {
    auto tail = tail_window(operation, head.window);
    if (tail.window)
      if (auto mapped = adjacent_in_window(tail.window, edge, kind, presentation, forward);
          mapped.window)
        return {std::move(mapped)};
    if (!tail.window && !retry_acquisition(operation, tail.error))
      return {{}, tail.error};
  }
  return {{}, limit()};
}

struct SampleSpan {
  CursorPosition first;
  size_t last = 0;
};

struct BufferStorage {
  size_t bytes = 0, samples = 0;

  bool append(const Sample &block, size_t count) {
    const auto stride = block.bytes().size() / block.sample_count();
    const auto per_sample = stride + sizeof(size_t) + sizeof(CMSampleTimingInfo);
    if (count > (max_recording_read_bytes - bytes) / per_sample)
      return false;
    bytes += count * per_sample;
    samples += count;
    return true;
  }
};

struct ReleaseCF {
  void operator()(CFTypeRef value) const { CFRelease(value); }
};

CursorBuffer build_buffer(std::span<const SampleSpan> spans, TrackKind kind, size_t count) {
  const auto &begin = spans.front().first;
  if (spans.size() == 1) {
    auto buffer = begin.track(kind).copy_sample_buffer(begin.index, spans.front().last);
    return {buffer, buffer ? nil : cursor_error(MEErrorAllocationFailure)};
  }
  CMBlockBufferRef raw_block = nullptr;
  if (CMBlockBufferCreateEmpty(kCFAllocatorDefault, uint32_t(spans.size()), 0, &raw_block) != noErr)
    return {nullptr, cursor_error(MEErrorAllocationFailure)};
  const std::unique_ptr<std::remove_pointer_t<CMBlockBufferRef>, ReleaseCF> block(raw_block);
  std::vector<size_t> sizes(count);
  std::vector<CMSampleTimingInfo> timings(count);
  size_t at = 0;
  for (const auto &span : spans) {
    const auto &track = span.first.track(kind);
    const std::unique_ptr<std::remove_pointer_t<CMSampleBufferRef>, ReleaseCF> part(
        track.copy_sample_buffer(span.first.index, span.last));
    const auto length = CFIndex(span.last - span.first.index + 1);
    if (!part || CMSampleBufferGetNumSamples(part.get()) != length ||
        CMBlockBufferAppendBufferReference(block.get(), CMSampleBufferGetDataBuffer(part.get()), 0,
                                           0, 0) != noErr)
      return {nullptr, cursor_error(MEErrorAllocationFailure)};
    for (CFIndex i = 0; i < length; ++i, ++at) {
      sizes[at] = CMSampleBufferGetSampleSize(part.get(), i);
      if (CMSampleBufferGetSampleTimingInfo(part.get(), i, &timings[at]) != noErr)
        return {nullptr, cursor_error(MEErrorParsingFailure)};
    }
  }
  CMSampleBufferRef output = nullptr;
  const auto format = begin.track(kind).sample_format(begin.index);
  if (CMSampleBufferCreateReady(kCFAllocatorDefault, block.get(), format, CFIndex(count),
                                CFIndex(count), timings.data(), CFIndex(count), sizes.data(),
                                &output) != noErr)
    return {nullptr, cursor_error(MEErrorAllocationFailure)};
  if (kind == TrackKind::video) {
    auto attachments = CMSampleBufferGetSampleAttachmentsArray(output, true);
    if (!attachments) {
      CFRelease(output);
      return {nullptr, cursor_error(MEErrorAllocationFailure)};
    }
    at = 0;
    for (const auto &span : spans) {
      const auto &track = span.first.track(kind);
      for (auto index = span.first.index; index <= span.last; ++index, ++at) {
        const auto &sample = track.sample_block(index);
        auto dictionary = static_cast<CFMutableDictionaryRef>(
            const_cast<void *>(CFArrayGetValueAtIndex(attachments, CFIndex(at))));
        if (!sample.random_access)
          CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        if (sample.partial_sync)
          CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_PartialSync, kCFBooleanTrue);
        CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_DependsOnOthers,
                             sample.depends_on_others ? kCFBooleanTrue : kCFBooleanFalse);
        CFDictionarySetValue(dictionary, kCMSampleAttachmentKey_IsDependedOnByOthers,
                             sample.is_depended_on_by_others ? kCFBooleanTrue : kCFBooleanFalse);
      }
    }
  }
  return {output, nil};
}
} // namespace

CursorBookmark bookmark_cursor(TrackKind kind, const CursorPosition &position) {
  const auto &track = position.track(kind);
  const auto index = position.index;
  const auto &block = track.sample_block(index);
  auto earlier =
      position.window->begins_recording ? kCMTimeInvalid : track.samples().front().presentation;
  auto later = position.window->ends_recording ? kCMTimeInvalid
                                               : track.timestamp(track.sample_count() - 1, false);
  const auto include_earlier = [&](CMTime time) {
    if (!valid_cursor_time(earlier) || CMTimeCompare(time, earlier) > 0)
      earlier = time;
  };
  const auto include_later = [&](CMTime time) {
    if (!valid_cursor_time(later) || CMTimeCompare(time, later) < 0)
      later = time;
  };
  if (kind == TrackKind::audio) {
    if (index)
      include_earlier(track.timestamp(index - 1, true));
    if (index + 1 < track.sample_count())
      include_later(track.timestamp(index + 1, true));
  } else {
    for (const auto &sample : track.samples().first(index))
      include_earlier(sample.presentation);
    for (const auto &sample : track.samples().subspan(index + 1))
      include_later(sample.presentation);
  }
  return {position.window,
          position.window->replay,
          index,
          block.sample_count(),
          index - block.first_index(),
          track.timestamp(index, true),
          track.timestamp(index, false),
          track.sample_duration(index),
          block.decode,
          earlier,
          later,
          block.source_offset,
          block.source_end,
          block.source_audio_digest.has_value(),
          sample_digest(block),
          (__bridge id)track.sample_format(index),
          {BOOL(block.random_access), BOOL(block.partial_sync),
           BOOL(kind == TrackKind::video && !block.is_depended_on_by_others)},
          {YES, BOOL(block.is_depended_on_by_others), YES, BOOL(block.depends_on_others), NO, NO}};
}

CMTime confirmed_file_duration(ReadOperation &operation, const Window &head) {
  if (head->ends_recording)
    return head->recording->duration();
  const auto tail = tail_window(operation, head);
  return tail.window ? tail.window->recording->duration() : kCMTimeInvalid;
}

CursorMove seek_cursor(ReadOperation &operation, TrackKind kind, CMTime time) {
  if (CMTIME_IS_POSITIVE_INFINITY(time))
    return last_cursor(operation, kind, true);
  if (CMTIME_IS_NEGATIVE_INFINITY(time)) {
    auto head = operation.head();
    if (!head.window)
      return {{}, head.error};
    const auto index = head.window->recording->track(kind).decode_index(0, true);
    return {{std::move(head.window), index}};
  }
  if (!valid_cursor_time(time))
    return {{}, cursor_error(MEErrorInvalidParameter)};
  return seek(operation, kind, Target(time), true);
}

CursorMove last_cursor(ReadOperation &operation, TrackKind kind, bool presentation) {
  auto head = operation.head();
  if (!head.window)
    return {{}, head.error};
  auto tail = tail_window(operation, head.window);
  if (!tail.window)
    return {{}, tail.error};
  const auto range = bounds(*tail.window, kind, presentation);
  if (range.begin >= range.end)
    return {{}, limit()};
  const auto index = tail.window->recording->track(kind).decode_index(range.end - 1, presentation);
  return {{std::move(tail.window), index}};
}

CursorMove step_cursor(ReadOperation &operation, TrackKind kind, const CursorBookmark &bookmark,
                       CMTime delta, bool presentation) {
  if (!valid_cursor_time(delta))
    return {{}, cursor_error(MEErrorInvalidParameter)};
  if (auto error = operation.error())
    return {{}, error};
  if (!delta.value)
    return resolve_cursor(operation, kind, bookmark);
  // The confirmed cursor timestamp is enough to seek by time, even if its
  // sample's window has been evicted.
  const Target target(presentation ? bookmark.presentation : bookmark.decode, delta);
  if (auto window = bookmark.window.lock()) {
    if (auto local = local_seek(window, kind, target, presentation); local.position.window) {
      operation.touch(window);
      return local;
    }
  }
  return seek(operation, kind, target, presentation);
}

CursorMove step_cursor(ReadOperation &operation, TrackKind kind, const CursorBookmark &bookmark,
                       int64_t count, bool presentation) {
  if (auto error = operation.error())
    return {{}, error};
  auto resolved = resolve_cursor(operation, kind, bookmark, count, presentation);
  if (!resolved.position.window)
    return resolved;
  auto current = std::move(resolved.position);
  if (!count)
    return {std::move(current)};
  const bool forward = count > 0;
  auto remaining = count;
  for (int crossings = 0; crossings <= 16; ++crossings) {
    const auto &track = current.track(kind);
    const auto range = bounds(*current.window, kind, presentation);
    const auto index = order_index(track, current.index, presentation);
    if (index < range.begin || index >= range.end) {
      const auto time = track.timestamp(current.index, presentation);
      const auto replay = kind == TrackKind::video && presentation
                              ? replay_video_position(current, forward)
                              : std::nullopt;
      auto covering = seek(operation, kind, Target(time), presentation, replay,
                           kind == TrackKind::video && presentation && forward);
      if (!covering.position.window)
        return covering;
      const auto equivalent = map_position(current, covering.position.window, kind);
      if (!equivalent || covering.position.index != *equivalent)
        return {{}, limit()};
      current = std::move(covering.position);
      continue;
    }
    const auto within =
        std::clamp(remaining, -int64_t(index - range.begin), int64_t(range.end - 1 - index));
    current.index = track.decode_index(size_t(int64_t(index) + within), presentation);
    remaining -= within;
    if (!remaining || (forward ? current.window->ends_recording : current.window->begins_recording))
      return {std::move(current), nil, count - remaining};
    CMTime pcm_through = kCMTimeInvalid;
    if (forward && track.is_pcm()) {
      const auto period = track.sample_duration(current.index);
      if (period.value > 0 && remaining <= std::numeric_limits<int64_t>::max() / period.value)
        pcm_through = CMTimeAdd(track.timestamp(current.index, presentation),
                                CMTimeMake(remaining * period.value, period.timescale));
    }
    const auto pcm_advance = forward && track.is_pcm() ? uint64_t(remaining) : 0;
    auto next = adjacent(operation, kind, current, presentation, forward, pcm_through, pcm_advance);
    if (!next.position.window)
      return next;
    current = std::move(next.position);
  }
  return {{}, limit()};
}

CursorBuffer load_cursor_samples(ReadOperation &operation, TrackKind kind,
                                 const CursorBookmark &start, const CursorBookmark &end) try {
  if (auto error = operation.error())
    return {nullptr, error};
  const auto end_dts = end.decode;
  const auto audio_end =
      kind == TrackKind::audio &&
              CMFormatDescriptionEqual((__bridge CMFormatDescriptionRef)start.format,
                                       (__bridge CMFormatDescriptionRef)end.format)
          ? end_dts
          : kCMTimeInvalid;
  auto resolved = resolve_cursor(operation, kind, start, 0, false, audio_end);
  if (!resolved.position.window)
    return {nullptr, resolved.error};
  auto begin = std::move(resolved.position);
  if (begin.index < begin.track(kind).first_contiguous_decode_index() &&
      map_bookmark(end, begin.window, kind) != begin.index) {
    auto coverage =
        seek(operation, kind, Target(begin.track(kind).timestamp(begin.index, false)), false);
    if (!coverage.position.window)
      return {nullptr, coverage.error};
    const auto mapped = map_position(begin, coverage.position.window, kind);
    if (!mapped || *mapped != coverage.position.index)
      return {nullptr, limit()};
    begin = std::move(coverage.position);
  }
  const auto format = begin.track(kind).sample_format(begin.index);
  std::array<SampleSpan, max_recording_windows> spans;
  size_t span_count = 0;
  BufferStorage storage;
  while (span_count < spans.size()) {
    const auto &track = begin.track(kind);
    const auto range = bounds(*begin.window, kind, false);
    if (begin.index >= range.end)
      return {nullptr, limit()};
    const auto mapped = map_bookmark(end, begin.window, kind);
    if (mapped ? *mapped < begin.index
               : CMTimeCompare(end_dts, track.timestamp(begin.index, false)) < 0)
      return {nullptr, span_count ? limit() : cursor_error(MEErrorNoSamples)};
    if (!mapped && CMTimeCompare(end_dts, track.timestamp(range.end - 1, false)) <= 0)
      return {nullptr, limit()};
    const auto target = std::min(mapped.value_or(range.end - 1), range.end - 1);
    auto index = begin.index;
    for (; index <= target;) {
      const auto &block = track.sample_block(index);
      if (!CMFormatDescriptionEqual(track.sample_format(index), format))
        break;
      const auto stop = std::min(target + 1, block.first_index() + block.sample_count());
      if (!storage.append(block, stop - index))
        return {nullptr, limit()};
      index = stop;
    }
    if (index > begin.index)
      spans[span_count++] = {begin, index - 1};
    if (index <= target || (mapped && *mapped <= target)) {
      auto result = build_buffer(std::span(spans).first(span_count), kind, storage.samples);
      // PCM requests can fill the cache between delivering a picture and
      // advancing its cursor. Prefer to keep the last delivered video window.
      if (result.buffer && kind == TrackKind::video &&
          begin.window->identity->outer == KIRINO_OUTER_TLV)
        operation.touch(spans.front().first.window, /*delivered_video_buffer=*/true);
      if (kind == TrackKind::audio && supports_pcm_prefetch(*begin.window->identity) &&
          result.buffer && index > begin.index &&
          CMSampleBufferGetNumSamples(result.buffer) == CMItemCount(storage.samples))
        result.prefetch_after = CursorPosition{begin.window, index - 1};
      return result;
    }
    if (begin.window->ends_recording)
      return {nullptr, limit()};
    auto next = adjacent(operation, kind, {begin.window, target}, false, true, end_dts);
    if (!next.position.window)
      return {nullptr, next.error};
    begin = std::move(next.position);
    ++begin.index;
    if (begin.index >= begin.track(kind).sample_count())
      return {nullptr, limit()};
  }
  return {nullptr, limit()};
} catch (const std::bad_alloc &) {

  return {nullptr, cursor_error(MEErrorAllocationFailure)};
}

void prefetch_pcm(ReadOperation &operation, const CursorPosition &last) {
  if (last.window->ends_recording || operation.bytes_read() > 8 * mib)
    return;
  constexpr auto kind = TrackKind::audio;
  const auto through = CMTimeAdd(last.track(kind).timestamp(last.index, false), CMTimeMake(3, 2));
  auto edge = last;
  for (;;) {
    const auto range = bounds(*edge.window, kind, false);
    edge.index = range.end - 1;
    if (edge.window->ends_recording ||
        CMTimeCompare(edge.track(kind).timestamp(edge.index, false), through) >= 0)
      return;
    auto next = cached_adjacent(operation, edge, kind, false, true);
    if (!next.window)
      break;
    edge = std::move(next);
  }
  const auto offset = edge.track(kind).sample_block(edge.index).source_offset;
  if (offset < 0)
    return;
  auto head = operation.head();
  if (!head.window)
    return;
  const Target frontier(edge.track(kind).timestamp(edge.index, false));
  auto request =
      request_at(operation, *head.window, kind, false, frontier, 0.45L, uint64_t(offset));
  if (!request.target->stop_at_pcm_target)
    return;
  request.target->pcm_through = through;
  operation.prefetch(std::move(request));
}

} // namespace kirino::media_reader
