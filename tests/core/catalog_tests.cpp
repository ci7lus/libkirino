// SPDX-License-Identifier: MPL-2.0
#include "decoder_entry_probe.h"
#include "kirino/decode.h"
#include "kirino/demux.h"
#include "si_fixture.hpp"
#include "ts_fixture.hpp"
#include <iostream>
#include <memory>
using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;
using Catalog = std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)>;

static Catalog catalog(KirinoDemux *demux) {
  KirinoMediaCatalog *out = nullptr;
  CHECK_EQ(kirino_demux_media_catalog(demux, &out), KIRINO_OK);
  CHECK(out);
  return {out, kirino_media_catalog_release};
}

static void opaque_owned_catalog() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.service_id = 100;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  auto first = catalog(raw);
  const auto &v = *kirino_media_catalog_view(first.get());
  CHECK_EQ(v.service_count, 2);
  CHECK_EQ(v.track_count, 4);
  CHECK_GT(v.source.value, 0);
  for (size_t n = 0; n < v.track_count; ++n) {
    const auto &t = v.tracks[n];
    CHECK_EQ(t.id.source.value, v.source.value);
    CHECK_GT(t.id.value, 8191);
    CHECK(t.id.value != t.ts.pid);
    CHECK_GT(t.observed_offset, 0);
    CHECK_EQ(t.format, KIRINO_TRACK_FORMAT_TS);
    CHECK(t.selection.state != KIRINO_CAPABILITY_AVAILABLE);
  }
  auto unchanged = catalog(raw);
  CHECK_EQ(kirino_media_catalog_view(unchanged.get())->revision, v.revision);
  CHECK_EQ(first.get(), unchanged.get());
  kirino_media_catalog_retain(first.get());
  demux.reset();
  CHECK_EQ(v.tracks[0].ts.service_id, 100);
  kirino_media_catalog_release(first.get());
}

static void accepted_roster_and_metadata() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto source = memory.source();
  KirinoAnalysisConfig ac{};
  ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto analysis = si_test::analysis(&ac);
  KirinoDemuxConfig dc{};
  dc.service_id = 100;
  dc.observer = analysis.get();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &dc, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  auto first = catalog(raw);
  const auto old_id = kirino_media_catalog_view(first.get())->tracks[0].id;
  KirinoAnalysisProgress progress{};
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &progress), KIRINO_OK);
  uint64_t offset = progress.next_offset;
  uint8_t cc = 0;
  auto update = [&](uint8_t version, std::vector<fixture::Component> components) {
    si_test::Input bytes;
    bytes.cc[0] = bytes.cc[0x1000] = bytes.cc[0x1100] = cc++;
    bytes.add(0, fixture::pat());
    bytes.add(0x1100, fixture::pmt(200, 0x200, 0x201, 0));
    bytes.add(0x1000, fixture::pmt_tracks(100, 0x100, version, components));
    bytes.pad();
    CHECK_EQ(kirino_analysis_begin_epoch(analysis.get(), offset, nullptr), KIRINO_OK);
    si_test::feed(analysis.get(), bytes, offset);
    offset += bytes.bytes.size();
    return catalog(raw);
  };
  auto changed = update(
      1, {{0x1b, 0x100, {}},
          {0xf, 0x101, {0xc4, 12, 0xf2, 2, 0x10, 0xf, 0, 0xc0, 'j', 'p', 'n', 'e', 'n', 'g'}},
          {0x24, 0x102, {}}});
  CHECK_EQ(kirino_media_catalog_view(changed.get())->revision,
           kirino_media_catalog_view(first.get())->revision);
  auto si = si_test::snapshot(analysis.get());
  const auto &service = si_test::view(si).services[0];
  CHECK_EQ(service.id.value, kirino_media_catalog_view(first.get())->tracks[0].service.value);
  CHECK_EQ(service.component_count, 3);
  const auto &video = service.components[0];
  const auto &audio = service.components[1];
  CHECK(video.id.value != old_id.value);
  CHECK_EQ(video.stream_type, 0x1b);
  CHECK_EQ(audio.declared_audio_layout, KIRINO_AUDIO_DUAL_MONO);
  CHECK(audio.has_main_component);
  CHECK(audio.main_component);
  CHECK_EQ(audio.language_count, 2);
  CHECK_EQ(audio.languages[1].code[0], 'e');
  CHECK(audio.languages[1].secondary);
  const auto removed_id = video.id;
  auto removed = update(2, {{0xf, 0x101, {}}});
  auto missing = si_test::snapshot(analysis.get());
  CHECK_EQ(si_test::view(missing).services[0].component_count, 1);
  auto restored = update(3, {{0x1b, 0x100, {}}, {0xf, 0x101, {}}});
  auto current = si_test::snapshot(analysis.get());
  const auto id = si_test::view(current).services[0].components[0].id;
  CHECK(id.value != removed_id.value);
  CHECK(id.value != old_id.value);
  CHECK_EQ(kirino_media_catalog_view(first.get())->tracks[0].codec, KIRINO_CODEC_MPEG2VIDEO);
  CHECK_EQ(audio.languages[1].code[0], 'e');
}

static void headers_without_decoding() {
  const auto before = kirino_test_decoder_entries();
  for (const auto &name : {"mpeg2-mono.ts", "avc-stereo.ts", "mpeg2-surround.ts"}) {
    std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/" + name,
                       std::ios::binary);
    CHECK(file.good());
    fixture::MemorySource memory({std::istreambuf_iterator<char>(file), {}});
    auto source = memory.source();
    KirinoDemuxConfig config{};
    config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
    KirinoDemux *raw = nullptr;
    CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
    Demux demux(raw, kirino_demux_destroy);
    auto result = catalog(raw);
    const auto &v = *kirino_media_catalog_view(result.get());
    CHECK_GT(v.track_count, 0);
    bool known_audio = false;
    for (size_t n = 0; n < v.track_count; ++n) {
      const auto &t = v.tracks[n];
      if (t.kind == KIRINO_MEDIA_VIDEO) {
        CHECK_GT(t.video.width, 0);
        CHECK_EQ(t.video.dimensions_evidence, KIRINO_EVIDENCE_HEADER);
      }
      if (t.kind == KIRINO_MEDIA_AUDIO) {
        CHECK_GT(t.audio.channels, 0);
        CHECK_GT(t.audio.sample_rate, 0);
        CHECK(t.audio.layout != KIRINO_AUDIO_LAYOUT_UNKNOWN);
        known_audio = true;
      }
    }
    CHECK(known_audio);
  }
  const auto after = kirino_test_decoder_entries();
  CHECK_EQ(after.opens, before.opens);
  CHECK_EQ(after.sends, before.sends);
  CHECK_EQ(after.receives, before.receives);
}

static void caption_plane_declarations() {
  si_test::Input input;
  input.add(0, fixture::pat());
  input.add(0x1000, fixture::pmt_tracks(100, 0x100, 0,
                                        {{0x1b, 0x100, {}},
                                         {6, 0x120, {0x52, 1, 0x30, 0xfd, 3, 0, 8, 0x3d}},
                                         {6, 0x121, {0x52, 1, 0x38, 0xfd, 3, 0, 8, 0x3c}},
                                         {6, 0x122, {0x52, 1, 0x39, 0xfd, 3, 0, 8, 0x3e}},
                                         {6, 0x123, {0x52, 1, 0x40, 0xfd, 3, 0, 8, 0x3c}},
                                         {6, 0x124, {0xfd, 3, 0, 8, 0x3c}},
                                         {6, 0x125, {0x52, 1, 0x3a}},
                                         {6, 0x126, {0x52, 1, 0x3b, 0xfd, 3, 0, 8, 0x3d}},
                                         {6, 0x127, {0x52, 1, 0x3c, 0xfd, 3, 0, 0x12, 0x3c}}}));
  while (input.bytes.size() < 5 * 188)
    input.add(0x1fff, {});
  fixture::MemorySource memory(input.bytes);
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.service_id = 100;
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  auto owned = catalog(raw);
  const auto &v = *kirino_media_catalog_view(owned.get());
  CHECK_EQ(v.track_count, 9);
  const KirinoCaptionPlane expected[] = {
      KIRINO_CAPTION_PLANE_UNKNOWN,     KIRINO_CAPTION_PLANE_CAPTION,
      KIRINO_CAPTION_PLANE_SUPERIMPOSE, KIRINO_CAPTION_PLANE_SUPERIMPOSE,
      KIRINO_CAPTION_PLANE_UNKNOWN,     KIRINO_CAPTION_PLANE_UNKNOWN,
      KIRINO_CAPTION_PLANE_UNKNOWN,     KIRINO_CAPTION_PLANE_UNKNOWN,
      KIRINO_CAPTION_PLANE_UNKNOWN};
  for (size_t n = 0; n < v.track_count; ++n)
    CHECK_EQ(v.tracks[n].caption_plane, expected[n]);
}

static void declarations_and_unknown_headers() {
  si_test::Input input;
  input.add(0, fixture::pat());
  std::vector<fixture::Component> components{{0x1b, 0x100, {}}, {0x24, 0x110, {}}};
  for (auto type : {1, 2, 3, 9}) {
    const auto pid = uint16_t(0x120 + type);
    components.push_back(
        {0xf, pid, {0xc4, 9, 0xf2, uint8_t(type), uint8_t(type), 0xf, 0, 0x40, 'j', 'p', 'n'}});
  }
  input.add(0x1000, fixture::pmt_tracks(100, 0x100, 0, components));
  while (input.bytes.size() < 5 * 188)
    input.add(0x1fff, {});
  fixture::MemorySource memory(input.bytes);
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.service_id = 100;
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  auto result = catalog(raw);
  const auto &v = *kirino_media_catalog_view(result.get());
  CHECK_EQ(v.track_count, 6);
  CHECK_EQ(v.tracks[0].video.width, 0);
  CHECK_EQ(v.tracks[0].video.sar_num, 0);
  CHECK_EQ(v.tracks[0].video.color_primaries, 0);
  CHECK_EQ(v.tracks[0].video.color_evidence, KIRINO_EVIDENCE_UNKNOWN);
  CHECK_EQ(v.tracks[1].codec, KIRINO_CODEC_UNKNOWN);
  CHECK_EQ(v.tracks[1].kind, KIRINO_MEDIA_VIDEO);
  CHECK_EQ(v.tracks[1].selection.state, KIRINO_CAPABILITY_UNSUPPORTED);
  const KirinoAudioPresentationLayout layouts[] = {KIRINO_AUDIO_MONO, KIRINO_AUDIO_DUAL_MONO,
                                                   KIRINO_AUDIO_STEREO, KIRINO_AUDIO_SURROUND_5_1};
  for (size_t n = 0; n < 4; ++n) {
    const auto &t = v.tracks[n + 2];
    CHECK_EQ(t.audio.declared_layout, layouts[n]);
    CHECK_EQ(t.audio.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
    CHECK_EQ(t.audio.channels, 0);
    CHECK_EQ(t.audio.evidence, KIRINO_EVIDENCE_UNKNOWN);
    CHECK_EQ(t.language_count, 1);
  }
  const auto *same = result.get();
  for (size_t n = 0; n < 10000; ++n) {
    auto next = catalog(raw);
    CHECK_EQ(next.get(), same);
  }
}

static void identities_across_observers_and_epochs() {
  KirinoSourceIdentity *owner = nullptr;
  CHECK_EQ(kirino_source_identity_create(&owner), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      owner, kirino_source_identity_release);
  KirinoAnalysisConfig c{};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  c.identity = owner;
  auto a = si_test::analysis(&c), b = si_test::analysis(&c);
  si_test::Input initial;
  initial.add(0, si_test::pat());
  initial.add(0x100, si_test::pmt());
  initial.pad();
  si_test::feed(a.get(), initial);
  si_test::feed(b.get(), initial);
  auto first = si_test::snapshot(a.get()), second = si_test::snapshot(b.get());
  const auto id = si_test::view(first).services[0].components[0].id;
  const auto proof_offset = si_test::view(first).services[0].components[0].observed_offset;
  CHECK_EQ(id.value, si_test::view(second).services[0].components[0].id.value);
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 10000, nullptr), KIRINO_OK);
  si_test::feed(a.get(), initial, 10000);
  auto reread = si_test::snapshot(a.get());
  CHECK_EQ(id.value, si_test::view(reread).services[0].components[0].id.value);
  CHECK_EQ(proof_offset, si_test::view(reread).services[0].components[0].observed_offset);
  a.reset();
  b.reset();
  auto reopened = si_test::analysis(&c);
  si_test::feed(reopened.get(), initial);
  auto reused = si_test::snapshot(reopened.get());
  CHECK_EQ(id.value, si_test::view(reused).services[0].components[0].id.value);
  reopened.reset();
  auto after = si_test::analysis(&c);
  si_test::Input absent;
  absent.add(0, si_test::pat());
  absent.add(0x100, fixture::pmt_tracks(100, 0x1fff, 1, {}));
  absent.pad();
  si_test::feed(after.get(), absent);
  CHECK_EQ(kirino_analysis_begin_epoch(after.get(), 20000, nullptr), KIRINO_OK);
  si_test::feed(after.get(), initial, 20000);
  auto added = si_test::snapshot(after.get());
  CHECK(si_test::view(added).services[0].components[0].id.value != id.value);
  CHECK_EQ(si_test::view(first).services[0].components[0].id.value, id.value);
}

static void observer_limit_recovers_after_release() {
  KirinoSourceIdentity *raw = nullptr;
  CHECK_EQ(kirino_source_identity_create(&raw), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> owner(
      raw, kirino_source_identity_release);
  KirinoAnalysisConfig config{};
  config.identity = raw;
  std::vector<si_test::Analysis> observers;
  for (size_t n = 0; n < 16; ++n)
    observers.push_back(si_test::analysis(&config));
  KirinoAnalysis *denied = nullptr;
  CHECK_EQ(kirino_analysis_create(&config, &denied), KIRINO_LIMIT);
  CHECK(!denied);
  observers.pop_back();
  observers.push_back(si_test::analysis(&config));
  CHECK_EQ(observers.size(), 16);
}

static void decoder_trace_positive_control() {
  KirinoTrackView track{100, 0x101, KIRINO_CODEC_AAC, KIRINO_MEDIA_AUDIO, 1, 90000, nullptr, 0};
  KirinoDecoder *decoder = nullptr;
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &decoder), KIRINO_OK);
  CHECK_EQ(kirino_decoder_drain(decoder), KIRINO_OK);
  KirinoFrame *frame = nullptr;
  CHECK_EQ(kirino_decoder_receive(decoder, &frame), KIRINO_END);
  kirino_decoder_destroy(decoder);
  const auto entries = kirino_test_decoder_entries();
  CHECK_GT(entries.opens, 0);
  CHECK_GT(entries.sends, 0);
  CHECK_GT(entries.receives, 0);
}

static void si_consumer_quotas_do_not_starve_playback_catalog() {
  for (bool parsed_limit : {false, true}) {
    KirinoAnalysisConfig ac{};
    ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
    if (parsed_limit)
      ac.max_parsed_bytes = 128;
    else
      ac.max_snapshots = 1;
    auto observer = si_test::analysis(&ac);
    auto held = parsed_limit
                    ? std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)>(
                          nullptr, kirino_si_snapshot_release)
                    : si_test::snapshot(observer.get());
    fixture::MemorySource memory(fixture::multiplex(true));
    auto source = memory.source();
    KirinoDemuxConfig dc{};
    dc.service_id = 100;
    dc.observer = observer.get();
    KirinoDemux *raw = nullptr;
    CHECK_EQ(kirino_demux_open(&source, &dc, &raw), KIRINO_OK);
    Demux demux(raw, kirino_demux_destroy);
    bool before = false, after = false;
    auto initial = catalog(raw);
    for (unsigned n = 0; n < 4096; ++n) {
      auto current = catalog(raw);
      auto &view = *kirino_media_catalog_view(current.get());
      for (size_t i = 0; i < view.track_count; ++i) {
        CHECK_GT(view.tracks[i].id.value, 0);
        before |= view.tracks[i].ts.pid == 0x100;
        after |= view.tracks[i].ts.pid == 0x300;
      }
      KirinoPacket *packet = nullptr;
      auto status = kirino_demux_next(raw, &packet);
      kirino_packet_release(packet);
      if (status == KIRINO_END)
        break;
      CHECK(status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_INVALID_DATA);
    }
    CHECK(before);
    CHECK(after);
    KirinoAcquisitionSummary state{};
    CHECK_EQ(kirino_analysis_query(observer.get(), &state), KIRINO_OK);
    if (parsed_limit)
      CHECK(state.pat.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
    else {
      KirinoSISnapshot *extra = nullptr;
      CHECK_EQ(kirino_analysis_snapshot(observer.get(), 0, &extra), KIRINO_LIMIT);
      CHECK(!extra);
      CHECK_EQ(si_test::view(held).service_count, 0);
    }
    demux.reset();
    CHECK_GT(kirino_media_catalog_view(initial.get())->tracks[0].id.value, 0);
  }
}

int main() {
  try {
    decoder_trace_positive_control();
    si_consumer_quotas_do_not_starve_playback_catalog();
    opaque_owned_catalog();
    accepted_roster_and_metadata();
    headers_without_decoding();
    declarations_and_unknown_headers();
    caption_plane_declarations();
    identities_across_observers_and_epochs();
    observer_limit_recovers_after_release();
    std::cout << "PASS catalog\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
