// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "recording.hpp"
#include "ts_fixture.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

using namespace kirino::media_reader;

namespace {
struct Bytes {
  std::vector<uint8_t> data;
  uint64_t length = data.size();
  size_t cursor = 0;
  size_t stop = data.size();
  KirinoStatus terminal = KIRINO_END;
  size_t read_bytes = 0;
  bool report_changed_length = false;
  bool seekable = true;

  KirinoSource source() {
    return {this,
            [](void *p) {
              auto &self = *static_cast<Bytes *>(p);
              return KirinoSourceInfo{
                  true, self.seekable, true,
                  self.length +
                      (self.report_changed_length && self.read_bytes >= self.stop ? 1 : 0)};
            },
            [](void *p, uint8_t *destination, size_t capacity) -> KirinoReadResult {
              auto &self = *static_cast<Bytes *>(p);
              auto offset = self.cursor;
              if (offset >= self.stop)
                return {self.terminal, 0, offset};
              auto count = std::min(capacity, self.stop - offset);
              std::memcpy(destination, self.data.data() + offset, count);
              self.cursor += count;
              self.read_bytes += count;
              return {KIRINO_OK, count, offset};
            },
            [](void *p, int64_t offset, KirinoSeekWhence whence) -> KirinoSeekResult {
              auto &self = *static_cast<Bytes *>(p);
              if (whence != KIRINO_SEEK_SET || offset < 0 || uint64_t(offset) > self.length)
                return {KIRINO_UNSUPPORTED, -1};
              self.cursor = size_t(offset);
              return {KIRINO_OK, offset};
            },
            [](void *) {},
            [](void *) {},
            [](void *) {}};
  }
};

Bytes read_fixture(const char *path) {
  std::ifstream file(path, std::ios::binary);
  CHECK(file);
  Bytes bytes{{std::istreambuf_iterator<char>(file), {}}};
  CHECK(bytes.length > 4096);
  return bytes;
}

std::vector<uint8_t> first_raw_aac(const Bytes &input) {
  constexpr int fixture_audio_pid = 0x101;
  std::vector<uint8_t> pes;
  for (size_t offset = 0; offset + 188 <= input.data.size(); offset += 188) {
    const auto *packet = input.data.data() + offset;
    CHECK_EQ(packet[0], 0x47);
    if (((packet[1] & 31) << 8 | packet[2]) != fixture_audio_pid || !(packet[3] & 0x10))
      continue;
    if ((packet[1] & 0x40) && !pes.empty())
      break;
    auto start = (packet[3] & 0x20) ? 5 + packet[4] : 4;
    CHECK(start <= 188);
    pes.insert(pes.end(), packet + start, packet + 188);
  }
  CHECK(pes.size() > 16);
  CHECK(pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && pes[3] == 0xc0);
  size_t start = 9 + pes[8];
  size_t end = 6 + (size_t(pes[4]) << 8 | pes[5]);
  CHECK(start + 7 < end && end <= pes.size());
  CHECK(pes[start] == 0xff && (pes[start + 1] & 0xf1) == 0xf1);
  CHECK(pes[start + 1] & 1);
  const size_t frame_size =
      ((pes[start + 3] & 3) << 11) | (pes[start + 4] << 3) | (pes[start + 5] >> 5);
  CHECK(frame_size > 7 && frame_size <= end - start);
  return {pes.begin() + start + 7, pes.begin() + start + frame_size};
}

std::vector<uint8_t> payload(CMSampleBufferRef sample) {
  std::vector<uint8_t> bytes(CMSampleBufferGetTotalSampleSize(sample));
  CHECK_EQ(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(sample), 0, bytes.size(),
                                      bytes.data()),
           noErr);
  return bytes;
}

void check_time(CMTime time, int64_t ticks) {
  CHECK(CMTIME_IS_NUMERIC(time));
  CHECK_EQ(CMTimeCompare(time, CMTimeMake(ticks, 90000)), 0);
}

void short_recording(const char *path) {
  auto source = read_fixture(path);
  source.seekable = false;
  auto expected_audio = first_raw_aac(source);
  auto result = open_recording(source.source());
  CHECK_EQ(result.status, KIRINO_OK);
  CHECK(result.recording);
  CHECK_EQ(source.read_bytes, source.length);

  auto &video = result.recording->track(TrackKind::video);
  auto &audio = result.recording->track(TrackKind::audio);
  CHECK_EQ(video.samples().size(), 10u);
  CHECK_EQ(audio.samples().size(), 19u);
  CHECK_EQ(CMFormatDescriptionGetMediaSubType(video.format()), kCMVideoCodecType_MPEG2Video);
  auto size = CMVideoFormatDescriptionGetDimensions(video.format());
  CHECK_EQ(size.width, 160);
  CHECK_EQ(size.height, 96);
  auto field_count =
      CMFormatDescriptionGetExtension(video.format(), kCMFormatDescriptionExtension_FieldCount);
  auto field_order =
      CMFormatDescriptionGetExtension(video.format(), kCMFormatDescriptionExtension_FieldDetail);
  int fields = 0;
  CHECK(field_count &&
        CFNumberGetValue(static_cast<CFNumberRef>(field_count), kCFNumberIntType, &fields));
  CHECK_EQ(fields, 2);
  CHECK(field_order && CFEqual(field_order, kCMFormatDescriptionFieldDetail_TemporalTopFirst));
  const auto matrix =
      CMFormatDescriptionGetExtension(video.format(), kCMFormatDescriptionExtension_YCbCrMatrix);
  CHECK(matrix && CFEqual(matrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2));

  auto asbd = CMAudioFormatDescriptionGetStreamBasicDescription(audio.format());
  CHECK(asbd);
  CHECK_EQ(asbd->mFormatID, kAudioFormatMPEG4AAC);
  CHECK_EQ(asbd->mSampleRate, 48000);
  CHECK_EQ(asbd->mChannelsPerFrame, 2u);
  CHECK_EQ(asbd->mFramesPerPacket, 1024u);
  size_t cookie_size = 0;
  auto *cookie = static_cast<const uint8_t *>(
      CMAudioFormatDescriptionGetMagicCookie(audio.format(), &cookie_size));
  CHECK(cookie && cookie_size > 2 && cookie[0] == 3);
  constexpr std::array<uint8_t, 4> aac_lc_48khz_stereo_config{0x05, 0x02, 0x11, 0x90};
  CHECK(std::search(cookie, cookie + cookie_size, aac_lc_48khz_stereo_config.begin(),
                    aac_lc_48khz_stereo_config.end()) != cookie + cookie_size);

  CHECK(video.requires_reordering());
  CHECK(!audio.requires_reordering());
  constexpr std::array<size_t, 10> presentation{0, 2, 3, 1, 5, 6, 4, 8, 9, 7};
  CHECK(std::ranges::equal(video.presentation_order(), presentation));
  check_time(video.samples()[0].presentation, 1920);
  check_time(video.samples()[0].decode, -1680);
  check_time(video.samples()[1].presentation, 12720);
  check_time(video.samples()[1].decode, 1920);
  check_time(audio.samples()[0].presentation, 0);
  check_time(audio.samples()[0].duration, 1920);
  // The final picture in presentation order extends past audio and the final decode-order picture.
  check_time(result.recording->duration(), 37920);
  CHECK(video.samples()[0].random_access);
  CHECK(!video.samples()[0].depends_on_others);
  CHECK(video.samples()[2].depends_on_others);
  CHECK(!video.samples()[2].is_depended_on_by_others);
  CHECK(!video.samples()[4].random_access);
  CHECK(!video.samples()[4].depends_on_others);

  auto first_video = video.copy_sample_buffer(0);
  auto predictive_video = video.copy_sample_buffer(1);
  auto first_audio = audio.copy_sample_buffer(0);
  CHECK(first_video && predictive_video && first_audio);
  CHECK(!video.copy_sample_buffer(video.samples().size()));
  result.recording.reset();
  source.data.clear();
  CHECK_EQ(CMSampleBufferGetNumSamples(first_video), 1);
  CHECK_EQ(CMSampleBufferGetNumSamples(first_audio), 1);
  check_time(CMSampleBufferGetDecodeTimeStamp(first_video), -1680);
  check_time(CMSampleBufferGetPresentationTimeStamp(first_audio), 0);
  CHECK(CMFormatDescriptionGetMediaSubType(CMSampleBufferGetFormatDescription(first_audio)) ==
        kAudioFormatMPEG4AAC);
  auto video_bytes = payload(first_video);
  constexpr std::array<uint8_t, 4> sequence{0, 0, 1, 0xb3};
  CHECK(video_bytes.size() >= 4);
  CHECK(std::ranges::equal(sequence, std::span(video_bytes).first(4)));
  CHECK(payload(first_audio) == expected_audio);
  auto attachments = CMSampleBufferGetSampleAttachmentsArray(predictive_video, false);
  CHECK(attachments && CFArrayGetCount(attachments) == 1);
  CHECK(CFDictionaryGetValue(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)),
                             kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue);
  CFRelease(first_audio);
  CFRelease(predictive_video);
  CFRelease(first_video);
}

void source_failures(const char *path) {
  auto truncated = read_fixture(path);
  truncated.stop = truncated.data.size() * 3 / 4;
  auto early_end = open_recording(truncated.source());
  CHECK_EQ(early_end.status, KIRINO_IO_ERROR);
  CHECK(!early_end.recording);

  truncated.cursor = truncated.read_bytes = 0;
  truncated.terminal = KIRINO_IO_ERROR;
  auto failed_read = open_recording(truncated.source());
  CHECK_EQ(failed_read.status, KIRINO_IO_ERROR);
  CHECK(!failed_read.recording);

  truncated.cursor = truncated.read_bytes = 0;
  truncated.report_changed_length = true;
  auto changed = open_recording(truncated.source());
  CHECK_EQ(changed.status, KIRINO_SOURCE_CHANGED);
  CHECK(!changed.recording);

  auto oversized = read_fixture(path);
  oversized.length = 32 * 1024 * 1024 + 1;
  auto refused = open_recording(oversized.source());
  CHECK_EQ(refused.status, KIRINO_LIMIT);
  CHECK(!refused.recording);
  CHECK_EQ(oversized.read_bytes, 0u);
}

void aggregate_read_limit(const char *path) {
  auto source = read_fixture(path);
  constexpr size_t budget = 32 * 1024 * 1024, packet_size = 188;
  const auto padded_length = (budget / packet_size) * packet_size;
  const auto content_length = source.data.size();
  CHECK_EQ(content_length % packet_size, 0u);
  source.data.resize(padded_length, 0xff);
  constexpr std::array<uint8_t, 4> null_packet{0x47, 0x1f, 0xff, 0x10};
  for (size_t offset = content_length; offset < padded_length; offset += packet_size)
    std::ranges::copy(null_packet, source.data.begin() + offset);
  source.length = source.stop = padded_length;

  source.seekable = false;
  auto linear = open_recording(source.source());
  CHECK_EQ(linear.status, KIRINO_OK);
  CHECK(linear.recording);
  CHECK_EQ(source.read_bytes, padded_length);

  source.seekable = true;
  source.cursor = source.read_bytes = 0;
  auto reread = open_recording(source.source());
  CHECK_EQ(reread.status, KIRINO_LIMIT);
  CHECK(!reread.recording);
  CHECK_EQ(source.read_bytes, budget);
}

void transport_wrappers(const char *path) {
  auto input = read_fixture(path);
  input.seekable = false;
  const auto plain = open_recording(input.source());
  CHECK_EQ(plain.status, KIRINO_OK);
  for (size_t stride : {188u, 192u, 204u}) {
    Bytes wrapped{fixture::wrapping(input.data, stride)};
    wrapped.seekable = false;
    const auto result = open_recording(wrapped.source());
    CHECK_EQ(result.status, KIRINO_OK);
    CHECK_EQ(wrapped.read_bytes, wrapped.length);
    CHECK_EQ(CMTimeCompare(result.recording->duration(), plain.recording->duration()), 0);
    for (auto kind : {TrackKind::video, TrackKind::audio}) {
      const auto &expected = plain.recording->track(kind);
      const auto &actual = result.recording->track(kind);
      CHECK(CFEqual(expected.format(), actual.format()));
      CHECK_EQ(actual.samples().size(), expected.samples().size());
      CHECK(std::ranges::equal(actual.presentation_order(), expected.presentation_order()));
      for (size_t i = 0; i < actual.samples().size(); ++i) {
        const auto &want = expected.samples()[i];
        const auto &got = actual.samples()[i];
        CHECK_EQ(CMTimeCompare(got.presentation, want.presentation), 0);
        CHECK_EQ(CMTimeCompare(got.decode, want.decode), 0);
        CHECK_EQ(CMTimeCompare(got.duration, want.duration), 0);
        auto want_buffer = expected.copy_sample_buffer(i);
        auto got_buffer = actual.copy_sample_buffer(i);
        CHECK(want_buffer && got_buffer);
        CHECK(payload(got_buffer) == payload(want_buffer));
        CFRelease(got_buffer);
        CFRelease(want_buffer);
      }
    }

    auto partial_head = wrapped.data;
    partial_head.insert(partial_head.begin(), 120, 0xff);
    Bytes fragment{std::move(partial_head)};
    fragment.seekable = false;
    const auto resumed = open_recording(fragment.source());
    CHECK_EQ(resumed.status, KIRINO_OK);
    CHECK_EQ(CMTimeCompare(resumed.recording->duration(), plain.recording->duration()), 0);
    const auto &first = result.recording->track(TrackKind::video).samples().front();
    const auto &after_fragment = resumed.recording->track(TrackKind::video).samples().front();
    CHECK_EQ(after_fragment.source_offset, first.source_offset + 120);

    wrapped.data.pop_back();
    Bytes truncated{std::move(wrapped.data)};
    const auto rejected = open_recording(truncated.source());
    CHECK_EQ(rejected.status, KIRINO_INVALID_DATA);
    CHECK(!rejected.recording);
  }
}

void duplicate_presentation_time(const char *path) {
  auto input = read_fixture(path);
  std::array<uint8_t *, 3> video_pes{};
  size_t count = 0;
  for (size_t offset = 0; offset + 188 <= input.data.size() && count < video_pes.size();
       offset += 188) {
    auto *packet = input.data.data() + offset;
    if (((packet[1] & 31) << 8 | packet[2]) != 0x100 || !(packet[1] & 0x40))
      continue;
    CHECK(packet[3] & 0x10);
    const auto start = (packet[3] & 0x20) ? 5 + packet[4] : 4;
    CHECK(start + 19 <= 188);
    auto *pes = packet + start;
    CHECK(pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && pes[3] == 0xe0);
    video_pes[count++] = pes;
  }
  CHECK_EQ(count, video_pes.size());
  auto *predictive = video_pes[1];
  const auto *bidirectional = video_pes[2];
  CHECK_EQ(predictive[7] & 0xc0, 0xc0);
  CHECK(bidirectional[7] & 0x80);
  std::copy_n(bidirectional + 9, 5, predictive + 9);
  predictive[9] = (predictive[9] & 0x0f) | 0x30;
  const auto result = open_recording(input.source());
  CHECK_EQ(result.status, KIRINO_INVALID_DATA);
  CHECK(!result.recording);
}

void open_gop_start(const char *path) {
  auto input = read_fixture(path);
  size_t video_pes_starts = 0;
  constexpr std::array<uint8_t, 4> null_packet{0x47, 0x1f, 0xff, 0x10};
  for (size_t offset = 0; offset + 188 <= input.data.size(); offset += 188) {
    auto *packet = input.data.data() + offset;
    if (((packet[1] & 31) << 8 | packet[2]) != 0x100)
      continue;
    video_pes_starts += bool(packet[1] & 0x40);
    if (video_pes_starts >= 5)
      continue;
    std::fill_n(packet, 188, 0xff);
    std::ranges::copy(null_packet, packet);
  }
  CHECK_EQ(video_pes_starts, 10u);

  const auto result = open_recording(input.source());
  CHECK_EQ(result.status, KIRINO_OK);
  const auto video = result.recording->track(TrackKind::video).samples();
  const auto audio = result.recording->track(TrackKind::audio).samples();
  CHECK_EQ(video.size(), 4u);
  CHECK_EQ(audio.size(), 19u);
  CHECK(video.front().random_access);
  check_time(video.front().presentation, 23520);
  check_time(video.front().decode, 12720);
  check_time(audio.front().presentation, 0);
  CHECK(std::ranges::all_of(video, [&](const Sample &sample) {
    return CMTimeCompare(sample.presentation, video.front().presentation) >= 0;
  }));
  check_time(result.recording->duration(), 37920);
}

void sample_limit(const char *path) {
  auto long_source = read_fixture(path);
  auto result = open_recording(long_source.source());
  CHECK_EQ(result.status, KIRINO_LIMIT);
  CHECK(!result.recording);
}

void window_with_unselected_audio_added(const char *path) {
  constexpr uint16_t pmt_pid = 0x1000, video_pid = 0x100, audio_pid = 0x101;
  const auto pmt = fixture::pmt_tracks(
      1, video_pid, 1, {{0x02, video_pid, {}}, {0x0f, audio_pid, {}}, {0x0f, 0x140, {}}});
  auto source = read_fixture(path);
  auto changed = read_fixture(path);
  size_t tables = 0;
  for (size_t offset = 0; offset + 188 <= changed.data.size(); offset += 188) {
    auto *packet = changed.data.data() + offset;
    const auto pid = uint16_t((packet[1] & 31) << 8 | packet[2]);
    if (pid != pmt_pid || ++tables < 8)
      continue;
    CHECK((packet[1] & 0x40) && (packet[3] & 0x30) == 0x10 && packet[4] == 0);
    CHECK_EQ(packet[5], 0x02);
    std::ranges::copy(pmt, packet + 5);
    std::fill(packet + 5 + pmt.size(), packet + 188, 0xff);
  }
  CHECK(tables >= 8);
  const auto expected = open_recording_window(source.source(), {});
  const auto actual = open_recording_window(changed.source(), {});
  CHECK_EQ(expected.status, KIRINO_OK);
  CHECK_EQ(actual.status, KIRINO_OK);
  for (auto kind : {TrackKind::video, TrackKind::audio}) {
    const auto &want = expected.recording->track(kind);
    const auto &got = actual.recording->track(kind);
    CHECK(CFEqual(got.format(), want.format()));
    CHECK_EQ(got.sample_count(), want.sample_count());
    CHECK_EQ(CMTimeCompare(got.timestamp(got.sample_count() - 1, true),
                           want.timestamp(want.sample_count() - 1, true)),
             0);
  }
}

void recording_windows(const char *path) {
  auto head_source = read_fixture(path);
  const auto head = open_recording_window(head_source.source(), {});
  CHECK_EQ(head.status, KIRINO_OK);
  CHECK(head.recording && head.identity && !head.confirmed_end);
  CHECK(!CMTIME_IS_NUMERIC(head.recording->duration()));
  CHECK(head_source.read_bytes < max_recording_read_bytes);
  check_time(head.recording->track(TrackKind::audio).samples().front().presentation, 0);

  auto suffix_source = read_fixture(path);
  const WindowRequest suffix_request{head.identity, suffix_source.length * 3 / 4, true};
  const auto suffix = open_recording_window(suffix_source.source(), suffix_request);
  CHECK_EQ(suffix.status, KIRINO_OK);
  CHECK(suffix.recording && suffix.identity == head.identity && suffix.confirmed_end);
  CHECK(suffix.physical_start > 0 && suffix_source.read_bytes < max_recording_read_bytes);
  CHECK_EQ(CMTimeCompare(suffix.recording->duration(), CMTimeMake(376 * 1024, 48000)), 0);
  const auto video = suffix.recording->track(TrackKind::video).samples();
  CHECK(video.front().partial_sync && video.front().source_offset >= 0);
  CHECK(CMTimeCompare(video[1].presentation, video.front().presentation) < 0);
  CHECK(CMTimeGetSeconds(video.back().presentation) > 7);

  auto time_source = read_fixture(path);
  const auto timed = open_recording_window(
      time_source.source(), {.identity = head.identity, .presentation_time = CMTimeMake(4, 1)});
  CHECK_EQ(timed.status, KIRINO_OK);
  CHECK(timed.recording && !timed.confirmed_end);
  const auto timed_video = timed.recording->track(TrackKind::video).samples();
  CHECK(CMTimeGetSeconds(timed_video.front().presentation) > 2);
  CHECK(CMTimeGetSeconds(timed_video.back().presentation) >= 4);

  auto timed_tail_source = read_fixture(path);
  const WindowRequest timed_tail_request{.identity = head.identity,
                                         .presentation_time = CMTimeMake(6, 1),
                                         .target = WindowTarget{.time = CMTimeMake(7, 1),
                                                                .track = TrackKind::audio,
                                                                .presentation = false,
                                                                .pcm_through = CMTimeMake(9, 1)}};
  const auto timed_tail = open_recording_window(timed_tail_source.source(), timed_tail_request);
  CHECK_EQ(timed_tail.status, KIRINO_OK);
  CHECK(timed_tail.confirmed_end);
  CHECK_EQ(CMTimeCompare(timed_tail.recording->duration(), suffix.recording->duration()), 0);

  auto replay_source = read_fixture(path);
  const auto replay = open_recording_window(replay_source.source(), suffix_request);
  CHECK_EQ(replay.status, KIRINO_OK);
  const auto repeated = replay.recording->track(TrackKind::video).samples();
  CHECK_EQ(repeated.size(), video.size());
  for (size_t i = 0; i < video.size(); ++i) {
    CHECK_EQ(repeated[i].source_offset, video[i].source_offset);
    CHECK_EQ(CMTimeCompare(repeated[i].presentation, video[i].presentation), 0);
    CHECK_EQ(CMTimeCompare(repeated[i].decode, video[i].decode), 0);
    CHECK(std::ranges::equal(repeated[i].bytes(), video[i].bytes()));
  }

  auto incomplete_source = read_fixture(path);
  incomplete_source.stop -= 188;
  const auto incomplete = open_recording_window(incomplete_source.source(), suffix_request);
  CHECK_EQ(incomplete.status, KIRINO_IO_ERROR);
  CHECK(!incomplete.recording && !incomplete.confirmed_end);
}
} // namespace

int main(int argc, char **argv) {
  CHECK_EQ(argc, 4);
  short_recording(argv[1]);
  source_failures(argv[1]);
  transport_wrappers(argv[1]);
  duplicate_presentation_time(argv[1]);
  open_gop_start(argv[1]);
  aggregate_read_limit(argv[3]);
  sample_limit(argv[2]);
  recording_windows(argv[2]);
  window_with_unselected_audio_added(argv[2]);
}
