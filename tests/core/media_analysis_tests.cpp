// SPDX-License-Identifier: MPL-2.0
#include "aac_catalog_fixture.hpp"
#include "decoder_entry_probe.h"
#include "input_probe_fixture.hpp"
#include "mmt_live_fixture.hpp"
#include "ts_fixture.hpp"
#include <iostream>
#include <kirino/analysis_runner.h>
#include <kirino/decode.h>
#include <memory>
using Run = std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)>;
using Result = std::unique_ptr<KirinoAnalysisResult, decltype(&kirino_analysis_result_release)>;

static fixture::Bytes load(const char *name, bool acceptance = false) {
  std::ifstream f(std::string(KIRINO_TEST_ROOT) +
                      (acceptance ? "/.local/acceptance/" : "/.local/fixtures/") + name + ".ts",
                  std::ios::binary);
  CHECK(f.good());
  return {std::istreambuf_iterator<char>(f), {}};
}

static void positive_control() {
  KirinoTrackView t{};
  t.id = {{1}, 0x100000001};
  t.service = {{1}, 0x100000000};
  t.observation = {{1}, 1};
  t.configuration_revision = 1;
  t.codec = KIRINO_CODEC_AAC;
  t.kind = KIRINO_MEDIA_AUDIO;
  t.framing = KIRINO_PAYLOAD_AAC_ADTS;
  t.time_base_num = 1;
  t.time_base_den = 90000;
  KirinoDecoder *d = nullptr;
  CHECK_EQ(kirino_decoder_create(&t, nullptr, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_decoder_drain(d), KIRINO_OK);
  KirinoFrame *f = nullptr;
  CHECK_EQ(kirino_decoder_receive(d, &f), KIRINO_END);
  kirino_decoder_destroy(d);
  auto n = kirino_test_decoder_entries();
  CHECK_GT(n.opens, 0u);
  CHECK_GT(n.sends, 0u);
  CHECK_GT(n.receives, 0u);
}

static Result run(KirinoSource source, KirinoAnalysisRequest request,
                  KirinoAnalysisRunState &state) {
  auto before = kirino_test_decoder_entries();
  KirinoAnalysisRun *raw = nullptr;
  CHECK_EQ(kirino_media_analysis_run_create(&source, &request, &raw), KIRINO_OK);
  Run r(raw, kirino_analysis_run_destroy);
  for (int i = 0; i < 100000; ++i) {
    CHECK_EQ(kirino_analysis_run_step(raw), KIRINO_OK);
    CHECK_EQ(kirino_analysis_run_query(raw, &state), KIRINO_OK);
    if (state.end != KIRINO_RUN_ACTIVE)
      break;
  }
  CHECK(state.end != KIRINO_RUN_ACTIVE);
  KirinoAnalysisResult *out = nullptr;
  CHECK_EQ(kirino_analysis_run_result(raw, &out), KIRINO_OK);
  auto after = kirino_test_decoder_entries();
  CHECK_EQ(after.opens, before.opens);
  CHECK_EQ(after.sends, before.sends);
  CHECK_EQ(after.receives, before.receives);
  return {out, kirino_analysis_result_release};
}

static void requested_headers() {
  fixture::MemorySource s(load("avc-stereo"));
  KirinoAnalysisRequest r{};
  r.information = KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS;
  KirinoAnalysisRunState q{};
  auto result = run(s.source(), r, q);
  CHECK_EQ(q.end, KIRINO_RUN_SATISFIED);
  CHECK(q.media_backend_started);
  CHECK_EQ(s.seek_calls, 0u);
  auto *view = kirino_analysis_result_view(result.get());
  CHECK(view->media);
  auto *m = kirino_media_catalog_view(view->media);
  CHECK_EQ(m->track_count, 2u);
  size_t video = 0, audio = 0;
  for (size_t i = 0; i < m->track_count; ++i) {
    auto &t = m->tracks[i];
    if (t.kind == KIRINO_MEDIA_VIDEO) {
      CHECK_EQ(t.video.width, 320);
      CHECK_EQ(t.video.height, 240);
      ++video;
    } else if (t.kind == KIRINO_MEDIA_AUDIO) {
      CHECK_EQ(t.audio.sample_rate, 48000u);
      ++audio;
    }
  }
  CHECK_EQ(video, 1u);
  CHECK_EQ(audio, 1u);
}

// The first access unit of an MMT recording gives its format, with no decoder.
static void mmt_headers_are_read_without_decoding() {
  fixture::MemorySource s(mmt_live_fixture::live_wire(6));
  KirinoAnalysisRequest r{};
  r.information = KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS;
  KirinoAnalysisRunState q{};
  auto result = run(s.source(), r, q);
  CHECK_EQ(q.end, KIRINO_RUN_SATISFIED);
  CHECK(q.media_backend_started);
  auto *view = kirino_analysis_result_view(result.get());
  CHECK(view->media);
  auto *m = kirino_media_catalog_view(view->media);
  CHECK_EQ(m->track_count, 1u);
  CHECK_EQ(m->tracks[0].kind, KIRINO_MEDIA_VIDEO);
  CHECK_GT(m->tracks[0].video.width, 0);
  CHECK_EQ(m->tracks[0].video.dimensions_evidence, KIRINO_EVIDENCE_HEADER);
  CHECK_EQ(m->tracks[0].decode.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(view->transport_capabilities.decode.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(view->transport_capabilities.display.state, KIRINO_CAPABILITY_AVAILABLE);
}

static void duration_request_preserves_dual_mono_headers() {
  for (bool duration : {false, true}) {
    fixture::MemorySource source(aac_fixture::transport({aac_fixture::pce()}));
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS;
    if (duration)
      request.information |= KIRINO_INFO_DURATION;
    request.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
    KirinoAnalysisRunState state{};
    auto result = run(source.source(), request, state);
    const auto *view = kirino_analysis_result_view(result.get());
    CHECK(view->media);
    const auto *media = kirino_media_catalog_view(view->media);
    CHECK_EQ(media->track_count, 1u);
    const auto &audio = media->tracks[0].audio;
    std::cout << "duration requested=" << duration << " audio layout=" << audio.layout
              << " channels=" << audio.channels << std::endl;
    CHECK_EQ(audio.layout, KIRINO_AUDIO_DUAL_MONO);
    CHECK_EQ(audio.channels, 2u);
    CHECK_EQ(audio.sample_rate, 44100u);
    CHECK_EQ(audio.evidence, KIRINO_EVIDENCE_HEADER);
  }
}

static void sequential_duration_requires_packet_eof() {
  fixture::MemorySource s(load("steady", true));
  KirinoAnalysisRequest r{};
  r.information = KIRINO_INFO_DURATION | KIRINO_INFO_TRACKS;
  r.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  KirinoAnalysisRunState q{};
  auto result = run(s.source(), r, q);
  std::cout << "duration end=" << q.end << " confidence=" << q.recording_time.confidence
            << " reason=" << q.recording_time.reason
            << " complete=" << q.recording_time.complete_input
            << " origin=" << q.recording_time.origin_observed << " bytes=" << q.source_bytes
            << " begin=" << q.recording_time.observed_begin
            << " end=" << q.recording_time.observed_end_offset << '\n';
  CHECK_EQ(q.end, KIRINO_RUN_SATISFIED);
  CHECK_EQ(q.recording_time.confidence, KIRINO_DURATION_CONFIRMED);
  CHECK(q.recording_time.complete_input);
  CHECK_GT(q.recording_time.duration.value, 0);
  CHECK_EQ(s.seek_calls, 0u);
  CHECK_EQ(q.source_bytes, s.bytes.size());
}

static void bounded_duration_does_not_seek_or_guess() {
  fixture::MemorySource s(load("duration-vbr", true));
  KirinoAnalysisRequest r{};
  r.information = KIRINO_INFO_DURATION;
  r.max_input_bytes = 256 * 1024;
  KirinoAnalysisRunState q{};
  auto result = run(s.source(), r, q);
  CHECK_EQ(q.end, KIRINO_RUN_BYTE_LIMIT);
  CHECK_EQ(q.recording_time.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(!q.recording_time.duration.valid);
  CHECK_LE(q.source_bytes, r.max_input_bytes);
  CHECK_EQ(s.seek_calls, 0u);
}

static void classified_profiles_keep_analysis_independent_of_media() {
  for (unsigned profile : {0, 1, 2}) {
    input_test::Bytes b;
    if (profile) {
      for (auto seq : {1u, 2u}) {
        const auto packet = input_test::signalling(seq);
        if (profile == 1) {
          auto ip = input_test::ipv4(packet);
          input_test::seal_udp_checksums(ip);
          input_test::append(b, input_test::tlv(1, ip));
        } else {
          input_test::append(
              b, input_test::tlv(3, input_test::compressed(1, seq == 1 ? 0x60 : 0x61, packet)));
        }
      }
    } else
      b = input_test::tlv(0xfe, {1, 2, 3});
    input_test::pad_tlv(b);
    input_test::pad_tlv(b);
    input_test::Source s(b);
    KirinoAnalysisRequest r{};
    r.information = KIRINO_INFO_TRACKS | KIRINO_INFO_SERVICES;
    KirinoAnalysisRunState q{};
    auto result = run(s.callbacks(), r, q);
    CHECK_EQ(q.end, profile ? KIRINO_RUN_EOF : KIRINO_RUN_UNSUPPORTED);
    CHECK_EQ(q.unsupported & KIRINO_INFO_SERVICES, profile ? 0u : uint32_t(KIRINO_INFO_SERVICES));
    CHECK_EQ(q.unsupported & KIRINO_INFO_TRACKS, profile ? 0u : uint32_t(KIRINO_INFO_TRACKS));
    CHECK_EQ(q.media_backend_started, profile != 0);
    CHECK(!kirino_analysis_result_view(result.get())->media);
    CHECK_EQ(kirino_analysis_result_view(result.get())->transport_capabilities.identify.state,
             KIRINO_CAPABILITY_AVAILABLE);
  }
}

static void missing_media_timestamps_stay_unknown_at_eof() {
  fixture::MemorySource source(load("mpeg2-mono"));
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_DURATION;
  KirinoAnalysisRunState q{};
  auto result = run(source.source(), request, q);
  CHECK_EQ(q.end, KIRINO_RUN_EOF);
  CHECK(q.recording_time.complete_input);
  CHECK_EQ(q.recording_time.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(q.recording_time.reason, KIRINO_TIME_INCOMPLETE);
  CHECK(!q.recording_time.duration.valid);
}

int main() {
  mmt_headers_are_read_without_decoding();
  try {
    positive_control();
    requested_headers();
    duration_request_preserves_dual_mono_headers();
    sequential_duration_requires_packet_eof();
    bounded_duration_does_not_seek_or_guess();
    classified_profiles_keep_analysis_independent_of_media();
    missing_media_timestamps_stay_unknown_at_eof();
    std::cout << "media_analysis: 7/7 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
