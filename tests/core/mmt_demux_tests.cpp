// SPDX-License-Identifier: MPL-2.0
#include "demux/demux_internal.hpp"
#include "demux/mmt_demux.hpp"
#include "input_probe_fixture.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "ts_fixture.hpp"
#include <future>
#include <iostream>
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

static void public_selection_admits_only_the_chosen_package() {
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
    const auto wire = two_package_wire();
    CHECK_EQ(kirino_analysis_feed(observed, wire.data(), wire.size(), 0), KIRINO_OK);
    KirinoSISnapshot *snapshot = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(observed, 0, &snapshot), KIRINO_OK);
    std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)> historical(
        snapshot, kirino_si_snapshot_release);
    const auto expected = kirino_si_snapshot_view(snapshot)->services[canonical ? 1 : 0].id;
    analysis.reset();
    fixture::MemorySource memory(wire);
    auto source = memory.source();
    KirinoInputConfig input_config{};
    input_config.identity = identity.get();
    KirinoInput *opened = nullptr;
    CHECK_EQ(kirino_input_create(&source, &input_config, &opened), KIRINO_OK);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(opened,
                                                                        kirino_input_release);
    KirinoDemuxConfig config{};
    config.input = opened;
    if (canonical)
      config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = expected}};
    KirinoDemux *raw = nullptr;
    CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
    std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
    std::set<uint64_t> emitted;
    for (;;) {
      KirinoPacket *packet = nullptr;
      const auto status = kirino_demux_next(raw, &packet);
      if (status == KIRINO_END)
        break;
      CHECK_EQ(status, KIRINO_OK);
      std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> sample(packet,
                                                                             kirino_packet_release);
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
    CHECK_EQ(packet->view.physical_offset, -1);
    CHECK(!packet->view.has_input_range);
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
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> sample(packet,
                                                                         kirino_packet_release);
  CHECK(!packet->native);
  CHECK_EQ(packet->view.codec, KIRINO_CODEC_HEVC);
  CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_END);
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(raw, {0, 1, 0, true}, &actual), KIRINO_UNSUPPORTED);
  KirinoByteSeekResult byte_seek{};
  CHECK_EQ(kirino_demux_seek_byte(raw, 0, &byte_seek), KIRINO_UNSUPPORTED);
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_demux_time_info(raw, &time), KIRINO_UNSUPPORTED);
  KirinoClockSnapshot *clock = nullptr;
  CHECK_EQ(kirino_demux_clock_snapshot(raw, &clock), KIRINO_UNSUPPORTED);
  uint64_t late = 42;
  CHECK_EQ(kirino_demux_retirement_late_bytes(raw, &late), KIRINO_UNSUPPORTED);
  CHECK_EQ(late, 0u);
  CHECK_EQ(kirino_demux_run_count(raw), 0u);
  demux.reset();
  CHECK_EQ(sample->view.payload[0], 0u);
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

static void public_preparation_deadline_includes_classification() {
  auto wire = input_test::tlv(3, input_test::compressed(1, 0x60, input_test::signalling(1)));
  input_test::append(
      wire, input_test::tlv(3, input_test::compressed(1, 0x61, input_test::signalling(2))));
  input_test::pad_tlv(wire);
  input_test::Source state(std::move(wire));
  state.finite = false;
  auto source = state.callbacks();
  source.read = [](void *context, uint8_t *bytes, size_t size) {
    auto &state = *static_cast<input_test::Source *>(context);
    if (!state.reads.load())
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    auto callbacks = state.callbacks();
    auto result = callbacks.read(context, bytes, size);
    if (result.status == KIRINO_OK)
      state.blocked = true;
    return result;
  };
  KirinoDemuxConfig config{};
  config.max_prepare_milliseconds = 250;
  KirinoDemux *raw = nullptr;
  const auto start = std::chrono::steady_clock::now();
  const auto status = kirino_demux_open(&source, &config, &raw);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> cleanup(raw, kirino_demux_destroy);
  CHECK_EQ(status, KIRINO_LIMIT);
  CHECK(!raw);
  CHECK(elapsed < std::chrono::milliseconds(350));
}

int main(int argc, char **argv) {
  try {
    if (argc > 1) {
      if (std::string_view(argv[1]) == "--deadline")
        public_preparation_deadline_includes_classification();
      else
        public_dispatch_rejects_ts_dvr_binding();
      return 0;
    }
    classified_prefix_is_replayed_and_packets_survive_backend();
    failed_open_reports_the_selector_refusal();
    public_dispatch_extracts_without_entering_ts_only_operations();
    information_updates_do_not_change_the_media_catalog();
    public_selection_admits_only_the_chosen_package();
    cancellation_unblocks_the_owned_source_reader();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
