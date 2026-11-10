// SPDX-License-Identifier: MPL-2.0
#include "aac_catalog_fixture.hpp"
#include "decoder_entry_probe.h"
#include "input_probe_fixture.hpp"
#include "mmt/hevc_format.hpp"
#include "mmt_live_fixture.hpp"
#include "ts_fixture.hpp"
#include <iostream>
#include <kirino/analysis_runner.h>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <memory>
#include <sys/mman.h>
#include <unistd.h>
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

static void null_media_source_is_invalid() {
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_TRACKS;
  KirinoAnalysisRun *created = nullptr;
  CHECK_EQ(kirino_media_analysis_run_create(nullptr, &request, &created), KIRINO_INVALID_DATA);
  CHECK(!created);
}

static void hevc_headers_accept_an_unpadded_access_unit() {
  const auto page = size_t(sysconf(_SC_PAGESIZE));
  auto *region = static_cast<uint8_t *>(
      mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
  CHECK(region != MAP_FAILED);
  CHECK_EQ(mprotect(region + page, page, PROT_NONE), 0);
  const auto &bytes = hevc_fixture::main;
  auto *unit = region + page - bytes.size();
  std::memcpy(unit, bytes.data(), bytes.size());
  kirino::mmt::Budget budget;
  const auto format = kirino::mmt::parse_hevc_format({unit, bytes.size()}, budget);
  CHECK(format);
  CHECK_GT(format->width, 0);
  CHECK_EQ(munmap(region, 2 * page), 0);
}

static void mmt_headers_follow_in_band_format_changes() {
  auto wire = mmt_live_fixture::valid_wire(1, uint64_t(100) << 32, 1, false);
  input_test::append(wire, mmt_live_fixture::valid_wire(2, uint64_t(101) << 32, 100, false,
                                                        hevc_fixture::multislice));
  input_test::append(wire, mmt_live_fixture::valid_wire(3, uint64_t(102) << 32, 200, true,
                                                        hevc_fixture::multislice));
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  int first_width = 0, last_width = 0;
  for (;;) {
    KirinoPacket *packet = nullptr;
    const auto status = kirino_demux_next(raw, &packet);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    kirino_packet_release(packet);
    KirinoMediaCatalog *catalog = nullptr;
    CHECK_EQ(kirino_demux_media_catalog(raw, &catalog), KIRINO_OK);
    const auto *view = kirino_media_catalog_view(catalog);
    CHECK_EQ(view->track_count, 1u);
    last_width = view->tracks[0].video.width;
    if (!first_width)
      first_width = last_width;
    kirino_media_catalog_release(catalog);
  }
  CHECK_EQ(first_width, 64);
  CHECK_EQ(last_width, 256);
}

static void mmt_duration_obeys_the_run_read_budget() {
  fixture::MemorySource source(mmt_live_fixture::live_wire(100));
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS | KIRINO_INFO_DURATION;
  request.max_input_bytes = 8192;
  request.max_reads = 3;
  KirinoAnalysisRunState state{};
  auto result = run(source.source(), request, state);
  CHECK_LE(source.read_calls, request.max_reads);
  CHECK_EQ(state.source_reads, source.read_calls);
  CHECK_LE(state.source_bytes, request.max_input_bytes);
  CHECK(state.end == KIRINO_RUN_BYTE_LIMIT || state.end == KIRINO_RUN_READ_LIMIT);
}

static void mmt_headers_share_the_run_retention_budget() {
  fixture::MemorySource source(mmt_live_fixture::live_wire(6));
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS;
  request.max_retained_bytes = 256 * 1024;
  KirinoAnalysisRunState state{};
  auto result = run(source.source(), request, state);
  CHECK_EQ(state.end, KIRINO_RUN_RETAIN_LIMIT);
  CHECK_LE(state.retained_bytes, request.max_retained_bytes);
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

int main(int argc, char **argv) {
  try {
    if (argc > 1 && std::string_view(argv[1]) == "mmt-budget") {
      mmt_duration_obeys_the_run_read_budget();
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "null-source") {
      null_media_source_is_invalid();
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "hevc-padding") {
      hevc_headers_accept_an_unpadded_access_unit();
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "mmt-format") {
      mmt_headers_follow_in_band_format_changes();
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "mmt-retention") {
      mmt_headers_share_the_run_retention_budget();
      return 0;
    }
    mmt_headers_are_read_without_decoding();
    mmt_duration_obeys_the_run_read_budget();
    null_media_source_is_invalid();
    hevc_headers_accept_an_unpadded_access_unit();
    mmt_headers_follow_in_band_format_changes();
    mmt_headers_share_the_run_retention_budget();
    positive_control();
    requested_headers();
    duration_request_preserves_dual_mono_headers();
    sequential_duration_requires_packet_eof();
    bounded_duration_does_not_seek_or_guess();
    classified_profiles_keep_analysis_independent_of_media();
    missing_media_timestamps_stay_unknown_at_eof();
    std::cout << "media_analysis: 13/13 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
