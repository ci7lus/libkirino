// SPDX-License-Identifier: MPL-2.0
#include "demux/demux_internal.hpp"
#include "demux/mmt_demux.hpp"
#include "input_probe_fixture.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "ts_fixture.hpp"
#include <array>
#include <future>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>

static auto two_package_wire() {
  using namespace mmt_package_fixture;
  auto wire = mmt_evidence_fixture::compressed(
      1, 0x60, mmt_fixture::signalling_mmtp(1, 0, video_mpt(101), 0x8000), 1);
  input_test::append(
      wire, mmt_evidence_fixture::compressed(
                1, 0x61, mmt_fixture::signalling_mmtp(2, 0, video_mpt(102, 0xf301), 0x8001)));
  for (uint16_t packet : {0xf300, 0xf301})
    for (uint32_t i = 0; i < 3; ++i) {
      const Bytes mfu =
          i == 1 ? Bytes{0, 0, 0, 3, 0x02, 0x01, 0x80} : Bytes{0, 0, 0, 2, 0x46, 0x01};
      input_test::append(wire, mmt_evidence_fixture::compressed(
                                   1, 0x61,
                                   mmt_fixture::mmtp_packet(packet, i + 1, 100U << 16U, i == 0,
                                                            mmt_fixture::mpu_payload(1, mfu))));
    }
  input_test::append(wire, mmt_fixture::tlv(0xff, {0xff, 0xff}));
  return wire;
}

static auto two_flow_wire(bool v6, bool reversed) {
  using input_test::Bytes;
  Bytes wire;
  for (const uint16_t port :
       reversed ? std::array<uint16_t, 2>{2000, 1000} : std::array<uint16_t, 2>{1000, 2000}) {
    input_test::append(
        wire,
        mmt_evidence_fixture::ordinary(
            v6, mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::video_mpt(101), 0x8000),
            port));
    for (uint32_t i = 0; i < 3; ++i) {
      const Bytes mfu = i == 1 ? Bytes{0, 0, 0, 3, 0x02, 0x01, uint8_t(port == 1000 ? 0x80 : 0x81)}
                               : Bytes{0, 0, 0, 2, 0x46, 0x01};
      input_test::append(wire, mmt_evidence_fixture::ordinary(
                                   v6,
                                   mmt_fixture::mmtp_packet(0xf300, i + 1, 100U << 16U, i == 0,
                                                            mmt_fixture::mpu_payload(1, mfu)),
                                   port));
    }
  }
  input_test::pad_tlv(wire);
  return wire;
}

static void actual_media_clock_binding_retains_distinct_observation_scopes() {
  auto wire = mmt_evidence_fixture::compressed(
      1, 0x60,
      mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0),
      1);
  input_test::append(
      wire, mmt_evidence_fixture::compressed(
                1, 0x61,
                mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::video_mpt(101), 0x8000)));
  for (uint32_t sequence : {1u, 2u, 3u}) {
    const std::vector<uint8_t> nal = sequence == 2
                                         ? std::vector<uint8_t>{0, 0, 0, 3, 0x26, 0x01, 0xac}
                                         : std::vector<uint8_t>{0, 0, 0, 2, 0x46, 0x01};
    input_test::append(wire,
                       mmt_evidence_fixture::compressed(
                           1, 0x61,
                           mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16U, sequence == 1,
                                                    mmt_fixture::mpu_payload(1, nal))));
  }
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                            kirino_input_release);
  KirinoAnalysisConfig request{};
  request.identity = input->identity;
  request.transport = KIRINO_TRANSPORT_MMT;
  request.mode = KIRINO_ANALYSIS_CONTINUOUS;
  request.observe_clock = true;
  KirinoAnalysis *observer = nullptr;
  CHECK_EQ(kirino_analysis_create(&request, &observer), KIRINO_OK);
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> analysis(
      observer, kirino_analysis_destroy);
  KirinoDemuxConfig config{};
  config.observer = observer;
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &opened, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *created = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &created), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> packet(created,
                                                                         kirino_packet_release);
  const auto stamp = kirino_packet_clock_stamp(created);
  CHECK(stamp.evidence);
  CHECK(stamp.time.valid);
  CHECK_EQ(stamp.native_epoch, kirino_packet_view(created)->epoch);
  KirinoAcquisitionSummary raw{};
  CHECK_EQ(kirino_demux_query_analysis(opened, &raw), KIRINO_OK);
  CHECK(raw.observation.acquisition_epoch !=
        kirino_packet_view(created)->observation.acquisition_epoch);
  demux.reset();
  analysis.reset();
  input_owner.reset();
  CHECK(kirino_packet_clock_stamp(created).evidence);
  CHECK_EQ(kirino_packet_clock_stamp(created).native_epoch, stamp.native_epoch);
}

static void optional_mmt_observation_does_not_gate_selected_media() {
  for (bool limited : {false, true})
    for (unsigned prior_state = 0; prior_state < 3; ++prior_state) {
      auto wire = two_package_wire();
      input_test::append(wire,
                         mmt_fixture::tlv(1, input_test::ipv4(input_test::Bytes(60 * 1024, 0))));
      input_test::pad_tlv(wire);
      fixture::MemorySource memory(wire);
      auto source = memory.source();
      KirinoInput *input = nullptr;
      CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
      std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(
          input, kirino_input_release);
      KirinoAnalysisConfig request{};
      request.identity = input->identity;
      request.transport = KIRINO_TRANSPORT_MMT;
      request.mode = KIRINO_ANALYSIS_CONTINUOUS;
      if (limited)
        request.max_bytes = 16 * 1024;
      KirinoAnalysis *observer = nullptr;
      CHECK_EQ(kirino_analysis_create(&request, &observer), KIRINO_OK);
      std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observer_owner(
          observer, kirino_analysis_destroy);
      if (prior_state)
        CHECK_EQ(kirino_analysis_feed(observer, wire.data(), wire.size(), 0), KIRINO_OK);
      if (prior_state == 2)
        CHECK_EQ(kirino_analysis_finish(observer), KIRINO_OK);
      KirinoAcquisitionSummary previous{};
      CHECK_EQ(kirino_analysis_query(observer, &previous), KIRINO_OK);
      KirinoDemuxConfig config{};
      config.observer = observer;
      KirinoDemux *raw = nullptr;
      CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
      std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw,
                                                                          kirino_demux_destroy);
      observer_owner.reset();
      KirinoServiceSelectionInfo selected{};
      CHECK_EQ(kirino_demux_selection_info(raw, &selected), KIRINO_OK);
      CHECK_EQ(selected.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
      CHECK_GT(selected.selected_service.value, 0u);
      size_t packets = 0;
      std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> held(nullptr,
                                                                           kirino_packet_release);
      for (;;) {
        KirinoPacket *packet = nullptr;
        const auto status = kirino_demux_next(raw, &packet);
        if (status == KIRINO_END)
          break;
        CHECK_EQ(status, KIRINO_OK);
        CHECK(packet);
        CHECK_EQ(kirino_packet_view(packet)->service.value, selected.selected_service.value);
        CHECK(++packets <= 16);
        if (!held)
          held.reset(packet);
        else
          kirino_packet_release(packet);
      }
      CHECK_GT(packets, 0u);
      KirinoAcquisitionSummary summary{};
      CHECK_EQ(kirino_demux_query_analysis(raw, &summary), KIRINO_OK);
      CHECK(summary.finished);
      CHECK_EQ(summary.selection.selected_service.value, selected.selected_service.value);
      CHECK_EQ(summary.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
      CHECK(summary.observation.acquisition_epoch != selected.observation.acquisition_epoch);
      if (prior_state)
        CHECK_GT(summary.observation.acquisition_epoch, previous.observation.acquisition_epoch);
      KirinoAnalysisProgress progress{};
      CHECK_EQ(kirino_analysis_progress(observer, &progress), KIRINO_OK);
      CHECK_EQ(progress.input_bytes, wire.size());
      if (limited)
        CHECK_GT(progress.discarded_input_bytes, 0u);
      else {
        CHECK_EQ(progress.discarded_input_bytes, 0u);
        KirinoSISnapshot *si = nullptr;
        CHECK_EQ(kirino_demux_analysis_snapshot(raw, 0, &si), KIRINO_OK);
        CHECK_EQ(kirino_si_snapshot_view(si)->service_count, 2u);
        kirino_si_snapshot_release(si);
      }
      demux.reset();
      input_owner.reset();
      CHECK_EQ(memory.references.load(), 1);
      CHECK_GT(held->view.payload_size, 0u);
    }
}

static void mmt_observer_requires_the_actual_source_transport_and_continuous_mode() {
  for (unsigned invalid = 0; invalid < 3; ++invalid) {
    fixture::MemorySource memory(two_package_wire());
    auto source = memory.source();
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                              kirino_input_release);
    CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
    const auto reads = memory.read_calls;
    KirinoAnalysisConfig request{};
    request.identity = invalid == 0 ? nullptr : input->identity;
    request.transport = invalid == 1 ? KIRINO_TRANSPORT_TS : KIRINO_TRANSPORT_MMT;
    request.mode = invalid == 2 ? KIRINO_ANALYSIS_FINITE : KIRINO_ANALYSIS_CONTINUOUS;
    KirinoAnalysis *observer = nullptr;
    CHECK_EQ(kirino_analysis_create(&request, &observer), KIRINO_OK);
    std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observer_owner(
        observer, kirino_analysis_destroy);
    KirinoDemuxConfig config{};
    config.observer = observer;
    KirinoDemux *raw = nullptr;
    const auto expected = invalid == 0   ? KIRINO_SOURCE_CHANGED
                          : invalid == 1 ? KIRINO_UNSUPPORTED
                                         : KIRINO_INVALID_DATA;
    CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), expected);
    CHECK(!raw);
    CHECK_EQ(memory.read_calls, reads);
    KirinoAnalysisProgress progress{};
    CHECK_EQ(kirino_analysis_progress(observer, &progress), KIRINO_OK);
    CHECK_EQ(progress.input_bytes, 0u);
  }
}

static void public_selection_admits_only_the_chosen_package() {
  for (unsigned carrier : {0, 1, 2})
    for (bool canonical : {false, true}) {
      KirinoSourceIdentity *created = nullptr;
      CHECK_EQ(kirino_source_identity_create(&created), KIRINO_OK);
      std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
          created, kirino_source_identity_release);
      KirinoAnalysisConfig analysis_config{};
      analysis_config.transport = KIRINO_TRANSPORT_MMT;
      analysis_config.identity = identity.get();
      KirinoAnalysis *observed = nullptr;
      CHECK_EQ(kirino_analysis_create(&analysis_config, &observed), KIRINO_OK);
      std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> analysis(
          observed, kirino_analysis_destroy);
      const auto wire = carrier ? two_flow_wire(carrier == 2, false) : two_package_wire();
      CHECK_EQ(kirino_analysis_feed(observed, wire.data(), wire.size(), 0), KIRINO_OK);
      KirinoSISnapshot *snapshot = nullptr;
      CHECK_EQ(kirino_analysis_snapshot(observed, 0, &snapshot), KIRINO_OK);
      std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)> historical(
          snapshot, kirino_si_snapshot_release);
      const auto expected =
          kirino_si_snapshot_view(snapshot)->services[canonical && !carrier ? 1 : 0].id;
      if (carrier) {
        const auto &view =
            kirino_si_snapshot_view(snapshot)->services[0].transport.value.mmt.context;
        CHECK_EQ(view.kind, KIRINO_MMT_CONTEXT_ORDINARY_UDP);
        CHECK_EQ(view.value.ordinary_udp.source_port, 1000u);
      }
      analysis.reset();
      fixture::MemorySource memory(carrier && canonical ? two_flow_wire(carrier == 2, true) : wire);
      auto source = memory.source();
      KirinoInputConfig input_config{};
      input_config.identity = identity.get();
      KirinoInput *opened = nullptr;
      CHECK_EQ(kirino_input_create(&source, &input_config, &opened), KIRINO_OK);
      std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(opened,
                                                                          kirino_input_release);
      KirinoDemuxConfig config{};
      if (canonical)
        config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = expected}};
      KirinoDemux *raw = nullptr;
      CHECK_EQ(kirino_demux_open_input(opened, &config, &raw, nullptr), KIRINO_OK);
      std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw,
                                                                          kirino_demux_destroy);
      std::set<uint64_t> emitted;
      for (;;) {
        KirinoPacket *packet = nullptr;
        const auto status = kirino_demux_next(raw, &packet);
        if (status == KIRINO_END)
          break;
        CHECK_EQ(status, KIRINO_OK);
        std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> sample(
            packet, kirino_packet_release);
        CHECK_EQ(kirino_packet_view(packet)->service.source.value, expected.source.value);
        emitted.insert(kirino_packet_view(packet)->service.value);
      }
      CHECK_EQ(emitted.size(), 1u);
      CHECK_EQ(*emitted.begin(), expected.value);
      KirinoCatalog *catalog = nullptr;
      CHECK_EQ(kirino_demux_catalog(raw, &catalog), KIRINO_OK);
      std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> current(
          catalog, kirino_catalog_release);
      CHECK_EQ(kirino_catalog_view(catalog)->selected_service.value, expected.value);
      CHECK_EQ(kirino_si_snapshot_view(snapshot)->service_count, 2u);
    }
}

static auto classified_wire(bool video) {
  auto wire = input_test::tlv(
      3, input_test::compressed(
             1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_fixture::discovery_message())));
  input_test::append(wire, mmt_fixture::discovery_stream());
  if (video)
    mmt_fixture::append_video_access_unit(wire, 1);
  return wire;
}

static void mmt_compressed_admission_precedes_sample_reservation() {
  struct Admission {
    bool refuse = false;
    size_t calls = 0;
    uint64_t peak = 0;

    static KirinoStatus admit(void *context, KirinoMediaKind kind, uint64_t projected) {
      auto &self = *static_cast<Admission *>(context);
      CHECK_EQ(kind, KIRINO_MEDIA_VIDEO);
      CHECK_GT(projected, sizeof(kirino::mmt::Sample));
      ++self.calls;
      self.peak = std::max(self.peak, projected);
      return self.refuse ? KIRINO_CANCELLED : KIRINO_OK;
    }
  };

  for (bool refuse : {false, true}) {
    fixture::MemorySource memory(two_package_wire());
    auto source = memory.source();
    KirinoInput *raw_input = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &raw_input), KIRINO_OK);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(raw_input,
                                                                        kirino_input_release);
    CHECK_EQ(kirino_input_probe(raw_input), KIRINO_OK);
    kirino::mmt::Budget budget;
    Admission admission{refuse};
    KirinoDemuxConfig config{};
    config.buffer_admission_context = &admission;
    config.buffer_admission = Admission::admit;
    std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> held(nullptr,
                                                                         kirino_packet_release);
    {
      kirino::demux::MMTDemux backend(*input, config, budget);
      const auto opened = backend.initialize();
      if (refuse) {
        CHECK_EQ(opened, KIRINO_LIMIT);
        CHECK_EQ(admission.calls, 1u);
        CHECK_EQ(budget.usage(kirino::mmt::StorageKind::sample).peak_bytes, 0u);
      } else {
        CHECK_EQ(opened, KIRINO_OK);
        KirinoPacket *packet = nullptr;
        CHECK_EQ(backend.next(&packet), KIRINO_OK);
        held.reset(packet);
        CHECK_GT(admission.calls, 0u);
        CHECK_GT(admission.peak, held->view.payload_size + sizeof(KirinoPacket));
        CHECK_EQ(backend.next(&packet), KIRINO_END);
        CHECK(!packet);
      }
    }
    input.reset();
    CHECK_EQ(memory.references.load(), 1);
    if (held)
      CHECK_GT(held->view.payload_size, 0u);
    held.reset();
    CHECK_EQ(budget.usage().bytes, 0u);
  }
}

static void failed_open_reports_the_selector_refusal() {
  fixture::MemorySource memory(classified_wire(true));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 101}};
  KirinoDemux *raw = nullptr;
  KirinoDemuxOpenInfo report{};
  CHECK_EQ(kirino_demux_open_with_info(&source, &config, &raw, &report), KIRINO_UNSUPPORTED);
  CHECK(!raw);
  CHECK_EQ(report.input.inner, KIRINO_INNER_MMT);
  CHECK_EQ(report.selection.acquisition.state, KIRINO_ACQUISITION_UNSUPPORTED);
  CHECK_EQ(report.selection.observation.source.value, report.input.source.value);
  CHECK_EQ(report.selection.selected_service.value, 0u);
  fixture::MemorySource unread(classified_wire(true));
  source = unread.source();
  config.selection = {99, {}};
  CHECK_EQ(kirino_demux_open_with_info(&source, &config, &raw, &report), KIRINO_INVALID_DATA);
  CHECK(!raw);
  CHECK_EQ(unread.read_calls, 0u);
}

static void classified_prefix_is_replayed_and_packets_survive_backend() {
  auto wire = classified_wire(true);
  fixture::MemorySource memory(std::move(wire));
  auto source = memory.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> owner(input, kirino_input_release);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  KirinoInputInfo info{};
  kirino_input_info(input, &info);
  CHECK_EQ(info.inner, KIRINO_INNER_MMT);
  kirino::mmt::Budget budget;
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> packet(nullptr,
                                                                         kirino_packet_release);
  std::unique_ptr<KirinoCatalog> catalog;
  {
    KirinoDemuxConfig config{};
    kirino::demux::MMTDemux backend(*input, config, budget);
    CHECK_EQ(backend.initialize(), KIRINO_OK);
    catalog = backend.catalog();
    CHECK_EQ(catalog->view.service_count, 1u);
    CHECK_EQ(catalog->view.track_count, 3u);
    CHECK(!backend.catalog_changed(*catalog));
    KirinoPacket *raw = nullptr;
    CHECK_EQ(backend.next(&raw), KIRINO_OK);
    packet.reset(raw);
    CHECK_EQ(packet->view.codec, KIRINO_CODEC_HEVC);
    CHECK(packet->view.payload_size > 0);
    CHECK(packet->view.has_input_range);
    CHECK(packet->view.input_begin < packet->view.input_end);
    CHECK_EQ(packet->view.physical_offset, int64_t(packet->view.input_begin));
    CHECK_EQ(backend.next(&raw), KIRINO_END);
    CHECK(!raw);
  }
  owner.reset();
  CHECK_EQ(memory.references.load(), 1);
  CHECK_EQ(packet->view.payload[0], 0u);
  CHECK_EQ(catalog->view.tracks[0].transport.kind, KIRINO_TRANSPORT_MMT);
  CHECK_GT(catalog->view.tracks[0].transport.value.mmt.asset_id.size, 0u);
  packet.reset();
  catalog.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void public_dispatch_extracts_without_entering_ts_only_operations() {
  fixture::MemorySource memory(classified_wire(true));
  auto source = memory.source();
  KirinoDemux *raw = nullptr;
  KirinoDemuxOpenInfo info{};
  CHECK_EQ(kirino_demux_open_with_info(&source, nullptr, &raw, &info), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  CHECK_EQ(kirino_demux_input_support(&info.input), KIRINO_DEMUX_INPUT_SUPPORTED);
  CHECK_EQ(info.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK(info.selection.selected_service.value > UINT32_MAX);
  CHECK(!raw->format);
  CHECK(!raw->analysis);
  KirinoCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw, &catalog), KIRINO_OK);
  std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> snapshot(
      catalog, kirino_catalog_release);
  CHECK(!kirino_demux_catalog_changed(raw, catalog));
  KirinoMediaCatalog *rich = nullptr;
  CHECK_EQ(kirino_demux_media_catalog(raw, &rich), KIRINO_OK);
  std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> media(
      rich, kirino_media_catalog_release);
  const auto &mv = *kirino_media_catalog_view(rich);
  CHECK_EQ(mv.selected_service.value, info.selection.selected_service.value);
  CHECK_EQ(mv.track_count, snapshot->view.track_count);
  CHECK_GT(mv.revision, 0u);
  bool hevc = false;
  for (size_t n = 0; n < mv.track_count; ++n) {
    const auto &t = mv.tracks[n];
    CHECK_EQ(t.transport.kind, KIRINO_TRANSPORT_MMT);
    CHECK_EQ(t.demux.state, KIRINO_CAPABILITY_AVAILABLE);
    if (t.codec == KIRINO_CODEC_HEVC) {
      hevc = true;
      CHECK_EQ(t.decode.state, KIRINO_CAPABILITY_PENDING);
    }
    if (t.codec == KIRINO_CODEC_B62)
      CHECK_EQ(t.decode.state, KIRINO_CAPABILITY_PENDING);
  }
  CHECK(hevc);
  KirinoMediaCatalog *again = nullptr;
  CHECK_EQ(kirino_demux_media_catalog(raw, &again), KIRINO_OK);
  CHECK(again == rich);
  kirino_media_catalog_release(again);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> sample(packet,
                                                                         kirino_packet_release);
  CHECK(!packet->native);
  CHECK(packet->view.physical_offset >= int64_t(mv.observed_offset));
  CHECK_EQ(packet->view.codec, KIRINO_CODEC_HEVC);
  const auto *run = kirino_packet_run(packet);
  CHECK(run && run->run_id);
  CHECK_EQ(run->track.id.value, packet->view.track.value);
  CHECK_EQ(run->track.configuration_revision, packet->view.configuration_revision);
  CHECK_EQ(run->epoch, packet->view.epoch);
  CHECK_EQ(run->track.transport.kind, KIRINO_TRANSPORT_MMT);
  CHECK_EQ(kirino_demux_run_count(raw), 1u);
  KirinoDemuxRunView listed{};
  CHECK_EQ(kirino_demux_run_at(raw, 0, &listed), KIRINO_OK);
  CHECK_EQ(listed.run_id, run->run_id);
  KirinoDemuxRunBufferInfo buffer{};
  CHECK_EQ(kirino_demux_run_buffer_info(raw, run->run_id, &buffer), KIRINO_OK);
  CHECK(!buffer.retired && !buffer.input_closed);
  CHECK_GT(buffer.configuration_bytes, 0u);
  CHECK_EQ(kirino_demux_set_run_buffer_limit(raw, run->run_id, buffer.configuration_bytes - 1),
           KIRINO_LIMIT);
  CHECK_EQ(kirino_demux_set_run_buffer_limit(raw, run->run_id, buffer.configuration_bytes),
           KIRINO_OK);
  CHECK_EQ(kirino_demux_seal_run(raw, run->run_id), KIRINO_INVALID_DATA);
  KirinoDemuxRunEnd end{};
  CHECK_EQ(kirino_demux_poll_run_end(raw, &end), KIRINO_AGAIN);
  CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_END);
  CHECK_EQ(kirino_demux_poll_run_end(raw, &end), KIRINO_OK);
  CHECK_EQ(end.run_id, run->run_id);
  CHECK_EQ(end.reason, KIRINO_RUN_END_SOURCE_END);
  CHECK_EQ(kirino_demux_poll_run_end(raw, &end), KIRINO_AGAIN);
  // The packet still owns the closed run, so it stays in the inventory.
  CHECK_EQ(kirino_demux_run_count(raw), 1u);
  CHECK_EQ(kirino_demux_seal_run(raw, run->run_id), KIRINO_OK);
  CHECK_EQ(kirino_demux_run_buffer_info(raw, run->run_id, &buffer), KIRINO_OK);
  CHECK(buffer.retired && buffer.sealing && buffer.input_closed);
  KirinoAcquisitionSummary information{};
  CHECK_EQ(kirino_demux_query_analysis(raw, &information), KIRINO_OK);
  CHECK(information.finished);
  CHECK_EQ(information.selection.selected_service.value, info.selection.selected_service.value);
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_demux_analysis_snapshot(raw, 0, &si), KIRINO_OK);
  CHECK_EQ(kirino_si_snapshot_view(si)->service_count, 1u);
  kirino_si_snapshot_release(si);
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(raw, {0, 1, 0, true}, &actual), KIRINO_UNSUPPORTED);
  // A byte seek on a seekable source reacquires and returns the first packet again.
  KirinoByteSeekResult byte_seek{};
  CHECK_EQ(kirino_demux_seek_byte(raw, 0, &byte_seek), KIRINO_OK);
  CHECK_EQ(byte_seek.seek_offset, 0u);
  CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
  CHECK_EQ(kirino_packet_view(packet)->codec, KIRINO_CODEC_HEVC);
  CHECK(kirino_packet_view(packet)->observation.acquisition_epoch >
        kirino_packet_view(sample.get())->observation.acquisition_epoch);
  kirino_packet_release(packet);
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_demux_time_info(raw, &time), KIRINO_UNSUPPORTED);
  KirinoClockSnapshot *clock = nullptr;
  CHECK_EQ(kirino_demux_clock_snapshot(raw, &clock), KIRINO_OK);
  CHECK(clock);
  CHECK(!kirino_clock_snapshot_view(clock)->recording_origin.estimated_utc.valid);
  kirino_clock_snapshot_release(clock);
  uint64_t late = 42;
  CHECK_EQ(kirino_demux_retirement_late_bytes(raw, &late), KIRINO_OK);
  CHECK_EQ(late, 0u);
  demux.reset();
  CHECK_EQ(sample->view.payload[0], 0u);
  CHECK_EQ(kirino_packet_run(sample.get())->track.codec, KIRINO_CODEC_HEVC);
  CHECK_GT(kirino_packet_run(sample.get())->track.transport.value.mmt.asset_id.size, 0u);
  CHECK_GT(media->view.tracks[0].transport.value.mmt.asset_id.size, 0u);
  CHECK_EQ(snapshot->view.tracks[0].transport.kind, KIRINO_TRANSPORT_MMT);
  CHECK_EQ(memory.references.load(), 1);
}

static void information_updates_do_not_change_the_media_catalog() {
  auto wire = classified_wire(false);
  for (size_t i = 0; i < 512; ++i)
    input_test::pad_tlv(wire);
  auto table = mmt_fixture::mh_tot_message();
  mmt_information_fixture::seal(table);
  input_test::append(wire, mmt_fixture::signalling_tlv(3, 0, table, 0x8005));
  fixture::MemorySource memory(std::move(wire));
  auto source = memory.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> owner(input, kirino_input_release);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  kirino::demux::MMTDemux backend(*input, {}, kirino::mmt::Budget{});
  CHECK_EQ(backend.initialize(), KIRINO_OK);
  auto before = backend.catalog();
  CHECK(before->mmt_information->time_tables.empty());
  KirinoPacket *packet = nullptr;
  CHECK_EQ(backend.next(&packet), KIRINO_END);
  CHECK(!packet);
  auto after = backend.catalog();
  CHECK_EQ(after->mmt_information->time_tables.size(), 1u);
  CHECK(after->mmt_information != before->mmt_information);
  CHECK(!backend.catalog_changed(*before));
}

static void packet_read_uses_its_requested_allowance() {
  for (const auto milliseconds : {50u, 1500u}) {
    struct DelayedSource : input_test::Source {
      using input_test::Source::Source;
      bool delay = false;
    };

    auto wire = classified_wire(false);
    for (size_t i = 0; i < 4096; ++i)
      input_test::pad_tlv(wire);
    DelayedSource state(std::move(wire));
    state.chunk = 64;
    auto source = state.callbacks();
    source.read = [](void *context, uint8_t *bytes, size_t size) {
      auto &state = *static_cast<DelayedSource *>(context);
      if (state.delay) {
        state.delay = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }
      return state.callbacks().read(context, bytes, size);
    };
    KirinoInput *raw = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &raw), KIRINO_OK);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(raw, kirino_input_release);
    CHECK_EQ(kirino_input_probe(raw), KIRINO_OK);
    KirinoDemuxConfig config{};
    config.max_recovery_milliseconds = milliseconds == 50 ? 1500 : 50;
    kirino::demux::MMTDemux backend(*raw, config, kirino::mmt::Budget{});
    CHECK_EQ(backend.initialize(), KIRINO_OK);
    state.delay = true;
    KirinoPacket *packet = nullptr;
    CHECK_EQ(backend.next(&packet, milliseconds), milliseconds == 50 ? KIRINO_LIMIT : KIRINO_END);
    CHECK(!state.delay);
    CHECK(!packet);
  }
}

static void cancellation_unblocks_the_owned_source_reader() {
  auto wire = classified_wire(false);
  for (size_t i = 0; i < 4096; ++i)
    input_test::pad_tlv(wire);
  input_test::Source source(std::move(wire));
  source.finite = false;
  source.chunk = 64;
  input_test::Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  kirino::demux::MMTDemux backend(*input.handle, {}, kirino::mmt::Budget{});
  CHECK_EQ(backend.initialize(), KIRINO_OK);
  source.blocked = true;
  const auto reads = source.reads.load();
  auto result = std::async(std::launch::async, [&] {
    KirinoPacket *packet = nullptr;
    return backend.next(&packet);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (source.reads.load() == reads && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  backend.cancel();
  CHECK(source.reads.load() > reads);
  CHECK(result.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK_EQ(result.get(), KIRINO_CANCELLED);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(backend.next(&packet), KIRINO_CANCELLED);
  CHECK(!packet);
}

static void public_dispatch_rejects_ts_dvr_binding() {
  fixture::MemorySource memory(classified_wire(true));
  auto source = memory.source();
  KirinoDVRClockBinding binding{};
  KirinoDemuxConfig config{};
  config.dvr_clock = &binding;
  KirinoDemux *raw = nullptr;
  const auto status = kirino_demux_open(&source, &config, &raw);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> cleanup(raw, kirino_demux_destroy);
  CHECK_EQ(status, KIRINO_UNSUPPORTED);
  CHECK(!raw);
}

static void preparation_budget_includes_classification() {
  using kirino::demux::remaining_prepare_milliseconds;
  using namespace std::chrono_literals;

  CHECK_EQ(remaining_prepare_milliseconds(250, 0ms), 250u);
  CHECK_EQ(remaining_prepare_milliseconds(250, 150ms), 100u);
  CHECK_EQ(remaining_prepare_milliseconds(250, 249ms), 1u);
  CHECK(!remaining_prepare_milliseconds(250, 250ms));
  CHECK(!remaining_prepare_milliseconds(250, 251ms));
}

static void public_open_passes_remaining_budget_to_mmt() {
  static constexpr uint32_t classification_ms = 10;
  input_test::Source state(classified_wire(true));
  auto source = state.callbacks();
  source.read = [](void *context, uint8_t *bytes, size_t size) {
    auto &state = *static_cast<input_test::Source *>(context);
    if (state.reads.load() == 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(classification_ms));
    return state.callbacks().read(context, bytes, size);
  };
  KirinoDemuxConfig config{};
  config.max_prepare_milliseconds = 60000;
  KirinoDemux *raw = nullptr;
  const auto start = std::chrono::steady_clock::now();
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(demux && demux->mmt);
  const auto remaining = demux->mmt->prepare_milliseconds();
  CHECK_LE(remaining, config.max_prepare_milliseconds - classification_ms);
  CHECK_LE(std::chrono::milliseconds(config.max_prepare_milliseconds),
           std::chrono::milliseconds(remaining) + elapsed);
}

static void public_preparation_deadline_cancels_read() {
  auto wire = input_test::tlv(3, input_test::compressed(1, 0x60, input_test::signalling(1)));
  input_test::append(
      wire, input_test::tlv(3, input_test::compressed(1, 0x61, input_test::signalling(2))));
  input_test::pad_tlv(wire);
  input_test::Source state(std::move(wire));
  state.finite = false;
  auto source = state.callbacks();
  source.read = [](void *context, uint8_t *bytes, size_t size) {
    auto &state = *static_cast<input_test::Source *>(context);
    auto result = state.callbacks().read(context, bytes, size);
    if (result.status == KIRINO_OK)
      state.blocked = true;
    return result;
  };
  source.cancel = [](void *context) {
    auto &state = *static_cast<input_test::Source *>(context);
    std::lock_guard lock(state.mutex);
    state.callbacks().cancel(context);
  };
  KirinoDemuxConfig config{};
  config.max_prepare_milliseconds = 250;
  KirinoDemux *raw = nullptr;
  const auto status = kirino_demux_open(&source, &config, &raw);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> cleanup(raw, kirino_demux_destroy);
  CHECK_EQ(status, KIRINO_LIMIT);
  CHECK(!raw);
}

static void complete_bitrate_survives_mmt_end_of_input() {
  using input_test::Bytes;
  Bytes descriptors;
  mmt_fixture::descriptor(descriptors, 0x8011, {0, 0});
  for (uint32_t sequence = 1; sequence <= 3; ++sequence)
    mmt_fixture::timing_descriptors(descriptors, sequence, 180000, 1, (100ULL + sequence) << 32U);
  Bytes body{0xfc, 2, 0, 101, 0, 0, 1};
  mmt_fixture::asset(body, 0xf300, "hev1", descriptors);
  Bytes mpt{0x20, 8};
  mmt_fixture::append_u16(mpt, body.size());
  input_test::append(mpt, body);

  auto wire = mmt_evidence_fixture::compressed(
      1, 0x60,
      mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0),
      1);
  input_test::append(
      wire, mmt_evidence_fixture::compressed(
                1, 0x61, mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::pa(mpt), 0x8000)));
  for (uint32_t sequence = 1; sequence <= 3; ++sequence) {
    const Bytes nal{0, 0, 0, 3, 0x26, 0x01, 0xac};
    input_test::append(wire,
                       mmt_evidence_fixture::compressed(
                           1, 0x61,
                           mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16U, true,
                                                    mmt_fixture::mpu_payload(sequence, nal))));
  }
  for (unsigned index = 0; index < 256; ++index)
    input_test::pad_tlv(wire);
  fixture::MemorySource memory(std::move(wire));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.observe_track_bitrates = true;
  config.max_recovery_bytes = 1024;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  const std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw,
                                                                            kirino_demux_destroy);
  KirinoTrackBitrate before_end{};
  unsigned count = 0;
  for (;;) {
    KirinoPacket *packet = nullptr;
    const auto status = kirino_demux_next(raw, &packet);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    CHECK(++count <= 3);
    kirino_packet_release(packet);
    (void)kirino_demux_track_bitrates(raw, &before_end, 1);
  }
  CHECK_EQ(count, 3u);
  CHECK_GT(before_end.payload_bytes, 0u);
  KirinoTrackBitrate after_end{};
  CHECK_EQ(kirino_demux_track_bitrates(raw, &after_end, 1), 1u);
  CHECK_EQ(after_end.bits_per_second, before_end.bits_per_second);
  CHECK_EQ(after_end.end_us, before_end.end_us);

  KirinoByteSeekResult seek{};
  CHECK_EQ(kirino_demux_seek_byte(raw, memory.bytes.size(), &seek), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_demux_track_bitrates(raw, nullptr, 0), 1u);
  CHECK_EQ(kirino_demux_seek_byte(raw, memory.bytes.size() - 1, &seek), KIRINO_END);
  CHECK_EQ(kirino_demux_track_bitrates(raw, nullptr, 0), 0u);
}

int main(int argc, char **argv) {
  try {
    if (argc > 1) {
      if (std::string_view(argv[1]) == "--deadline") {
        preparation_budget_includes_classification();
        public_open_passes_remaining_budget_to_mmt();
        public_preparation_deadline_cancels_read();
      } else {
        public_dispatch_rejects_ts_dvr_binding();
      }
      return 0;
    }
    complete_bitrate_survives_mmt_end_of_input();
    actual_media_clock_binding_retains_distinct_observation_scopes();
    classified_prefix_is_replayed_and_packets_survive_backend();
    mmt_compressed_admission_precedes_sample_reservation();
    optional_mmt_observation_does_not_gate_selected_media();
    mmt_observer_requires_the_actual_source_transport_and_continuous_mode();
    failed_open_reports_the_selector_refusal();
    public_dispatch_extracts_without_entering_ts_only_operations();
    information_updates_do_not_change_the_media_catalog();
    public_selection_admits_only_the_chosen_package();
    packet_read_uses_its_requested_allowance();
    cancellation_unblocks_the_owned_source_reader();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
