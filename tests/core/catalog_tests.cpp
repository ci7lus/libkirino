// SPDX-License-Identifier: MPL-2.0
#include "aac_catalog_fixture.hpp"
#include "catalog/codec_metadata.hpp"
#include "decoder_entry_probe.h"
#include "demux/demux_internal.hpp"
#include "kirino/decode.h"
#include "kirino/demux.h"
#include "si/si_internal.hpp"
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

static void selected_ts_readiness_ignores_an_unrelated_partial_pmt() {
  auto wire = fixture::multiplex(false);
  auto partial = fixture::pmt(100, 0x100, 0x101, 0);
  partial[7] = 1;
  partial.resize(partial.size() - 4);
  const auto crc = fixture::crc(partial);
  for (int bit = 24; bit >= 0; bit -= 8)
    partial.push_back(crc >> bit);
  for (size_t offset = 0; offset + 188 <= wire.size(); offset += 188) {
    const auto pid = ((wire[offset + 1] & 31) << 8) | wire[offset + 2];
    if (pid == 0x1000)
      std::copy(partial.begin(), partial.end(), wire.begin() + offset + 5);
  }
  for (bool automatic : {true, false}) {
    fixture::MemorySource memory(wire);
    auto source = memory.source();
    KirinoDemuxConfig config{};
    if (!automatic)
      config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 200}};
    KirinoDemux *raw = nullptr;
    CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
    Demux demux(raw, kirino_demux_destroy);
    const auto selected = catalog(raw);
    const auto id = kirino_media_catalog_view(selected.get())->selected_service;
    CHECK_GT(id.value, 0u);
    CHECK_EQ(raw->io.programs()->summary.components.state, KIRINO_ACQUISITION_PARTIAL);
    KirinoServiceSelectionInfo selection{};
    CHECK_EQ(kirino_demux_selection_info(raw, &selection), KIRINO_OK);
    CHECK_EQ(selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
    CHECK_EQ(selection.selected_service.value, id.value);
    KirinoAcquisitionSummary summary{};
    CHECK_EQ(kirino_demux_query_analysis(raw, &summary), KIRINO_OK);
    CHECK_EQ(summary.selection.selected_service.value, id.value);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
    CHECK_EQ(kirino_packet_view(packet)->service.value, id.value);
    kirino_packet_release(packet);
  }
}

static void canonical_ts_selection_reacquires_its_own_program() {
  KirinoSourceIdentity *created = nullptr;
  CHECK_EQ(kirino_source_identity_create(&created), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      created, kirino_source_identity_release);
  KirinoAnalysisConfig observed{};
  observed.identity = created;
  auto producer = si_test::analysis(&observed);
  const auto wire = fixture::multiplex(false);
  CHECK_EQ(kirino_analysis_feed(producer.get(), wire.data(), wire.size(), 0), KIRINO_OK);
  auto historical = si_test::snapshot(producer.get());
  KirinoServiceID selected{};
  for (size_t i = 0; i < si_test::view(historical).service_count; ++i)
    if (si_test::view(historical).services[i].transport.value.ts.service_id == 100)
      selected = si_test::view(historical).services[i].id;
  CHECK(selected.value > UINT32_MAX);
  producer.reset();
  for (bool headers : {false, true}) {
    fixture::MemorySource memory(wire);
    auto source = memory.source();
    KirinoInputConfig probe{};
    probe.identity = created;
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, &probe, &input), KIRINO_OK);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                              kirino_input_release);
    KirinoDemuxConfig config{};
    config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = selected}};
    config.inspection = headers ? KIRINO_INSPECTION_HEADERS_ONLY : KIRINO_INSPECTION_PLAYBACK;
    KirinoDemux *raw = nullptr;
    CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
    Demux demux(raw, kirino_demux_destroy);
    KirinoServiceSelectionInfo selection{};
    CHECK_EQ(kirino_demux_selection_info(raw, &selection), KIRINO_OK);
    CHECK_EQ(selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
    CHECK_EQ(selection.selected_service.value, selected.value);
    auto current = catalog(raw);
    CHECK_EQ(kirino_media_catalog_view(current.get())->selected_service.value, selected.value);
    if (!headers)
      for (size_t i = 0; i < 8; ++i) {
        KirinoPacket *packet = nullptr;
        CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
        CHECK_EQ(kirino_packet_view(packet)->service.value, selected.value);
        kirino_packet_release(packet);
      }
  }
}

static void dual_mono_pce_headers() {
  const auto before = kirino_test_decoder_entries();
  fixture::MemorySource memory(aac_fixture::transport({aac_fixture::pce()}));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  auto result = catalog(raw);
  const auto &view = *kirino_media_catalog_view(result.get());
  CHECK_EQ(view.track_count, 1);
  CHECK_EQ(view.tracks[0].audio.layout, KIRINO_AUDIO_DUAL_MONO);
  CHECK_EQ(view.tracks[0].audio.declared_layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  CHECK_EQ(view.tracks[0].audio.channels, 2);
  CHECK_EQ(view.tracks[0].audio.evidence, KIRINO_EVIDENCE_HEADER);
  const auto after = kirino_test_decoder_entries();
  CHECK_EQ(after.opens, before.opens);
  CHECK_EQ(after.sends, before.sends);
  CHECK_EQ(after.receives, before.receives);
}

static void aac_header_evidence_boundaries() {
  using namespace aac_fixture;
  using kirino::demux::AacHeaderState;
  for (auto layout : {Layout::dual, Layout::stereo, Layout::surround, Layout::duplicate}) {
    AacHeaderState state;
    state.observe(pce(layout));
    CHECK_EQ(state.presentation.layout, layout == Layout::dual       ? KIRINO_AUDIO_DUAL_MONO
                                        : layout == Layout::stereo   ? KIRINO_AUDIO_STEREO
                                        : layout == Layout::surround ? KIRINO_AUDIO_SURROUND_5_1
                                                                     : KIRINO_AUDIO_LAYOUT_UNKNOWN);
  }
  for (bool crc : {false, true}) {
    AacHeaderState state;
    state.observe(pce(Layout::dual, true, crc));
    CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_DUAL_MONO);
  }
  AacHeaderState state;
  state.observe(adts({0xe0}));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  state.observe(pce());
  CHECK_EQ(state.presentation.mask, 0);
  state.observe(adts({0xe0}));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_DUAL_MONO);
  state.observe(pce(Layout::duplicate));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_DUAL_MONO);
  state.observe(adts({0xe0}, 2));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_STEREO);
  state.observe(adts({0xe0}));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  state.observe(pce());
  state.observe(adts({0xe0}, 0, 3));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  CHECK_EQ(state.presentation.sample_rate, 48000);
  state.observe(pce());
  auto changed_profile = adts({0xe0});
  changed_profile[2] &= 0x3f;
  state.observe(changed_profile);
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  auto behind_audio = pce();
  behind_audio.erase(behind_audio.begin(), behind_audio.begin() + 7);
  behind_audio.insert(behind_audio.begin(), 0);
  state.observe(adts(behind_audio));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  auto truncated = pce();
  truncated.pop_back();
  state.observe(truncated);
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  state.observe(adts({0xa0}));
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  auto mismatch = pce();
  mismatch[2] = 0x4c;
  state.observe(mismatch);
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  auto concatenated = adts({0xe0}, 2);
  auto dual = pce();
  concatenated.insert(concatenated.end(), dual.begin(), dual.end());
  state.observe(concatenated);
  CHECK_EQ(state.presentation.layout, KIRINO_AUDIO_DUAL_MONO);
}

static void audio_metadata_revisions_without_track_changes() {
  using namespace aac_fixture;
  const auto before = kirino_test_decoder_entries();
  fixture::MemorySource memory(
      transport({adts({0xe0}), pce(), adts({0xe0}), adts({0xe0}, 2), adts({0xe0})}));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  Demux demux(new KirinoDemux(source, &config), kirino_demux_destroy);
  demux->header_initial_packets = 1;
  CHECK_EQ(demux->initialize(), KIRINO_OK);
  auto unknown = catalog(demux.get());
  const auto &original = *kirino_media_catalog_view(unknown.get());
  CHECK_EQ(original.tracks[0].audio.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  auto dual = catalog(demux.get());
  const auto &v = *kirino_media_catalog_view(dual.get());
  CHECK_EQ(v.tracks[0].id.value, original.tracks[0].id.value);
  CHECK_EQ(v.tracks[0].id.source.value, original.tracks[0].id.source.value);
  CHECK_EQ(v.tracks[0].audio.layout, KIRINO_AUDIO_DUAL_MONO);
  CHECK_GT(v.revision, original.revision);
  CHECK_EQ(original.tracks[0].audio.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  auto retained = catalog(demux.get());
  CHECK_EQ(retained.get(), dual.get());
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  auto stereo = catalog(demux.get());
  CHECK_EQ(kirino_media_catalog_view(stereo.get())->tracks[0].id.value, v.tracks[0].id.value);
  CHECK_EQ(kirino_media_catalog_view(stereo.get())->tracks[0].audio.layout, KIRINO_AUDIO_STEREO);
  CHECK_GT(kirino_media_catalog_view(stereo.get())->revision, v.revision);
  CHECK_EQ(v.tracks[0].audio.layout, KIRINO_AUDIO_DUAL_MONO);
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  auto reset = catalog(demux.get());
  CHECK_EQ(kirino_media_catalog_view(reset.get())->tracks[0].audio.layout,
           KIRINO_AUDIO_LAYOUT_UNKNOWN);
  auto frame = pce();
  AVPacket packet{};
  packet.data = frame.data();
  packet.size = int(frame.size());
  const auto *parameters = demux->format->streams[0]->codecpar;
  const auto native_channels = parameters->ch_layout.nb_channels;
  const auto native_rate = parameters->sample_rate;
  demux->observe_audio_header(v.tracks[0].id, packet);
  CHECK_EQ(parameters->ch_layout.nb_channels, native_channels);
  CHECK_EQ(parameters->sample_rate, native_rate);
  auto semantic = catalog(demux.get());
  CHECK_EQ(kirino_media_catalog_view(semantic.get())->tracks[0].audio.layout,
           KIRINO_AUDIO_DUAL_MONO);
  CHECK_GT(kirino_media_catalog_view(semantic.get())->revision,
           kirino_media_catalog_view(reset.get())->revision);
  CHECK_EQ(kirino_media_catalog_view(reset.get())->tracks[0].audio.layout,
           KIRINO_AUDIO_LAYOUT_UNKNOWN);
  const auto after = kirino_test_decoder_entries();
  CHECK_EQ(after.opens, before.opens);
  CHECK_EQ(after.sends, before.sends);
  CHECK_EQ(after.receives, before.receives);
}

static void audio_headers_do_not_follow_reused_pid() {
  using namespace aac_fixture;
  fixture::MemorySource memory(transport({pce(), adts({0xe0}), adts({0xe0})}, true));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  Demux demux(new KirinoDemux(source, &config), kirino_demux_destroy);
  demux->header_initial_packets = 1;
  CHECK_EQ(demux->initialize(), KIRINO_OK);
  auto first = catalog(demux.get());
  const auto &old = kirino_media_catalog_view(first.get())->tracks[0];
  CHECK_EQ(old.audio.layout, KIRINO_AUDIO_DUAL_MONO);
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  auto second = catalog(demux.get());
  const auto &current = kirino_media_catalog_view(second.get())->tracks[0];
  CHECK_EQ(old.transport.value.ts.pid, current.transport.value.ts.pid);
  CHECK(old.id.value != current.id.value);
  CHECK_EQ(current.audio.layout, KIRINO_AUDIO_LAYOUT_UNKNOWN);
  CHECK_EQ(old.audio.layout, KIRINO_AUDIO_DUAL_MONO);
}

static void audio_headers_reset_at_epoch_boundary() {
  using namespace aac_fixture;
  fixture::MemorySource memory(transport({pce(), adts({0xe0})}));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  Demux demux(new KirinoDemux(source, &config), kirino_demux_destroy);
  demux->header_initial_packets = 1;
  CHECK_EQ(demux->initialize(), KIRINO_OK);
  auto first = catalog(demux.get());
  CHECK_EQ(kirino_media_catalog_view(first.get())->tracks[0].audio.layout, KIRINO_AUDIO_DUAL_MONO);
  ++demux->epoch;
  demux->invalidate_runs(KIRINO_RUN_END_SEEK_INVALIDATION);
  CHECK_EQ(demux->inspect_header_packet(), KIRINO_OK);
  auto current = catalog(demux.get());
  CHECK_EQ(kirino_media_catalog_view(current.get())->tracks[0].audio.layout,
           KIRINO_AUDIO_LAYOUT_UNKNOWN);
  CHECK_EQ(kirino_media_catalog_view(first.get())->tracks[0].audio.layout, KIRINO_AUDIO_DUAL_MONO);
}

static void opaque_owned_catalog() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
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
    CHECK(t.id.value != t.transport.value.ts.pid);
    CHECK_GT(t.observed_offset, 0);
    CHECK_EQ(t.transport.kind, KIRINO_TRANSPORT_TS);
    CHECK(t.selection.state != KIRINO_CAPABILITY_AVAILABLE);
  }
  auto unchanged = catalog(raw);
  CHECK_EQ(kirino_media_catalog_view(unchanged.get())->revision, v.revision);
  CHECK_EQ(first.get(), unchanged.get());
  kirino_media_catalog_retain(first.get());
  demux.reset();
  CHECK_EQ(v.tracks[0].transport.value.ts.service_id, 100);
  kirino_media_catalog_release(first.get());
}

static void accepted_roster_and_metadata() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto source = memory.source();
  KirinoAnalysisConfig ac{};
  ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto analysis = si_test::analysis(&ac);
  KirinoDemuxConfig dc{};
  dc.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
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
  CHECK_EQ(video.transport.value.ts.stream_type, 0x1b);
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
        CHECK_GT(t.video.nominal_frame_rate.numerator, 0);
        CHECK_GT(t.video.nominal_frame_rate.denominator, 0);
        CHECK_EQ(t.video.nominal_frame_rate.evidence, KIRINO_EVIDENCE_HEADER);
        if (t.codec == KIRINO_CODEC_H264) {
          CHECK(t.codec_metadata.has_profile);
          CHECK(t.codec_metadata.has_level);
          CHECK(t.codec_metadata.profile_name != nullptr);
        }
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
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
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
  // MPEG-4 Visual is declared video that the player does not decode.
  std::vector<fixture::Component> components{{0x1b, 0x100, {}}, {0x10, 0x110, {}}};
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
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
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
  KirinoTrackView track{};
  track.id = {{1}, 0x100000001};
  track.service = {{1}, 0x100000000};
  track.observation = {{1}, 1};
  track.configuration_revision = 1;
  track.codec = KIRINO_CODEC_AAC;
  track.kind = KIRINO_MEDIA_AUDIO;
  track.framing = KIRINO_PAYLOAD_AAC_ADTS;
  track.time_base_num = 1;
  track.time_base_den = 90000;
  KirinoDecoder *decoder = nullptr;
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &decoder, nullptr), KIRINO_OK);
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
    dc.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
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
        before |= view.tracks[i].transport.value.ts.pid == 0x100;
        after |= view.tracks[i].transport.value.ts.pid == 0x300;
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
      CHECK(state.inventory.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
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

static void selection_rules() {
  KirinoMediaTrackView reference{};
  reference.id = {{1}, 42};
  reference.kind = KIRINO_MEDIA_AUDIO;
  reference.transport.kind = KIRINO_TRANSPORT_TS;
  reference.transport.value.ts.transport_stream_id = 7;
  reference.transport.value.ts.service_id = 100;
  reference.has_component_tag = true;
  reference.component_tag = 5;
  auto candidate = reference;
  candidate.id = {{2}, 43};
  auto resolve = [&](KirinoSourceID source, const KirinoMediaTrackView *tracks, size_t count) {
    return kirino_catalog_resolve_track(&reference, {1}, source, tracks, count);
  };
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_MATCHED);
  CHECK_EQ(resolve({2}, &candidate, 1).track.value, 43);
  candidate.id.source.value = 3;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_SERVICE_CHANGED);
  candidate.id = {{2}, 0};
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_SERVICE_CHANGED);
  candidate.id = {{2}, 43};
  reference.id.value = 0;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_MISSING_IDENTITY);
  reference.id.value = 42;
  CHECK_EQ(resolve({1}, &candidate, 1).reason, KIRINO_TRACK_MISSING);
  candidate.id = reference.id;
  CHECK_EQ(resolve({1}, &candidate, 1).reason, KIRINO_TRACK_MATCHED);
  reference.id.source.value = 0;
  candidate.id = reference.id;
  CHECK_EQ(resolve({1}, &candidate, 1).reason, KIRINO_TRACK_MATCHED);
  CHECK_EQ(resolve({1}, &candidate, 1).track.source.value, 0);
  CHECK_EQ(resolve({1}, &candidate, 1).track.value, 42);
  candidate.kind = KIRINO_MEDIA_VIDEO;
  CHECK_EQ(resolve({1}, &candidate, 1).reason, KIRINO_TRACK_MISSING);
  candidate.kind = reference.kind;
  candidate.id.source.value = 1;
  CHECK_EQ(resolve({1}, &candidate, 1).reason, KIRINO_TRACK_MISSING);
  reference.id.source.value = 1;
  candidate.id = {{2}, 43};
  KirinoMediaTrackView duplicate[] = {candidate, candidate};
  CHECK_EQ(resolve({2}, duplicate, 2).reason, KIRINO_TRACK_AMBIGUOUS_IDENTITY);
  candidate.component_tag = 6;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_MISSING);
  reference.has_component_tag = false;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_MISSING_IDENTITY);
  candidate.transport.value.ts.service_id = 101;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_SERVICE_CHANGED);
  reference.transport.kind = KIRINO_TRANSPORT_MMT;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_MISSING_IDENTITY);
  reference.transport.kind = KIRINO_TRANSPORT_TS;
  reference.has_component_tag = true;
  reference.transport.value.ts.has_original_network_id = true;
  reference.transport.value.ts.original_network_id = 9;
  candidate.transport.value.ts.service_id = 100;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_SERVICE_CHANGED);
  candidate.transport.value.ts.has_original_network_id = true;
  candidate.transport.value.ts.original_network_id = 9;
  candidate.component_tag = 5;
  CHECK_EQ(resolve({2}, &candidate, 1).reason, KIRINO_TRACK_MATCHED);

  KirinoMediaTrackView captions[3]{};
  for (size_t n = 0; n < 3; ++n) {
    captions[n].id = {{2}, n + 1};
    captions[n].kind = KIRINO_MEDIA_CAPTION;
    captions[n].caption_plane = KIRINO_CAPTION_PLANE_CAPTION;
  }
  captions[1].has_caption_subtitle_tag = true;
  captions[1].caption_subtitle_tag = 2;
  captions[2].has_caption_subtitle_tag = true;
  captions[2].caption_subtitle_tag = 1;
  auto select = [&](KirinoTrackID specified, bool language, uint8_t tag) {
    return kirino_catalog_select_caption(captions, 3, KIRINO_CAPTION_PLANE_CAPTION, specified,
                                         language, tag);
  };
  CHECK_EQ(select({}, false, 0).value, 1);
  CHECK_EQ(select({}, true, 1).value, 3);
  CHECK_EQ(select({}, true, 7).value, 0);
  CHECK_EQ(select(captions[0].id, true, 7).value, 1);
  captions[0].caption_plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE;
  CHECK_EQ(select(captions[0].id, false, 0).value, 0);
  captions[1].has_caption_subtitle_tag = captions[2].has_caption_subtitle_tag = false;
  CHECK_EQ(select({}, true, 7).value, 2);
}

static void codec_metadata_values() {
  using kirino::catalog::codec_metadata;
  using kirino::catalog::frame_rate;
  auto unknown = codec_metadata(AV_CODEC_ID_NONE, AV_PROFILE_UNKNOWN, AV_LEVEL_UNKNOWN,
                                KIRINO_EVIDENCE_HEADER);
  CHECK(!unknown.has_profile && !unknown.has_level);
  CHECK_EQ(unknown.evidence, KIRINO_EVIDENCE_UNKNOWN);
  auto avc = codec_metadata(AV_CODEC_ID_H264, AV_PROFILE_H264_HIGH, 41, KIRINO_EVIDENCE_HEADER);
  CHECK(avc.has_profile && avc.has_level);
  CHECK_EQ(avc.level_major, 4);
  CHECK_EQ(avc.level_minor, 1);
  auto hevc =
      codec_metadata(AV_CODEC_ID_HEVC, AV_PROFILE_HEVC_MAIN_10, 153, KIRINO_EVIDENCE_DECODED);
  CHECK_EQ(hevc.level_major, 5);
  CHECK_EQ(hevc.level_minor, 1);
  auto low = codec_metadata(AV_CODEC_ID_H264, AV_PROFILE_UNKNOWN, 9, KIRINO_EVIDENCE_HEADER);
  CHECK_EQ(std::string(low.level_name), "1b");
  auto mpeg =
      codec_metadata(AV_CODEC_ID_MPEG2VIDEO, AV_PROFILE_MPEG2_MAIN, 8, KIRINO_EVIDENCE_BACKEND);
  CHECK_EQ(std::string(mpeg.level_name), "Main");
  auto rate = frame_rate({60000, 2002}, KIRINO_EVIDENCE_HEADER);
  CHECK_EQ(rate.numerator, 30000);
  CHECK_EQ(rate.denominator, 1001);
  CHECK_EQ(frame_rate({0, 1}, KIRINO_EVIDENCE_HEADER).evidence, KIRINO_EVIDENCE_UNKNOWN);
}

int main() {
  codec_metadata_values();
  try {
    selection_rules();
    dual_mono_pce_headers();
    canonical_ts_selection_reacquires_its_own_program();
    selected_ts_readiness_ignores_an_unrelated_partial_pmt();
    aac_header_evidence_boundaries();
    audio_metadata_revisions_without_track_changes();
    audio_headers_do_not_follow_reused_pid();
    audio_headers_reset_at_epoch_boundary();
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
