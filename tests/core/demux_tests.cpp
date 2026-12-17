// SPDX-License-Identifier: MPL-2.0
#include "clock_fixture.hpp"
#include "demux/demux_internal.hpp"
#include "kirino/demux.h"
#include "ts_fixture.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <kirino/recording.h>
#include <memory>
using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;

static fixture::Bytes acceptance_bytes(const char *name) {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/acceptance/" + name,
                     std::ios::binary | std::ios::ate);
  CHECK(file.good());
  const auto length = file.tellg();
  CHECK_GT(length, 0);
  fixture::Bytes result(static_cast<size_t>(length));
  file.seekg(0);
  CHECK(file.good());
  file.read(reinterpret_cast<char *>(result.data()), static_cast<std::streamsize>(result.size()));
  CHECK(file.good());
  CHECK_EQ(file.gcount(), static_cast<std::streamsize>(result.size()));
  return result;
}

Demux open(fixture::MemorySource &memory, uint16_t service = 100) {
  auto source = memory.source();
  KirinoDemux *demux = nullptr;
  KirinoDemuxConfig config{};
  if (service)
    config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = service}};
  auto status = kirino_demux_open(&source, &config, &demux);
  if (status != KIRINO_OK)
    throw std::runtime_error("demux open status " + std::to_string(status));
  CHECK(demux);
  return {demux, kirino_demux_destroy};
}

// BS4K/8K TS carries HEVC video and LATM audio: they open with their parser
// storage accounted, and are delivered as media.
void hevc_and_latm_streams_open() {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/bs-hevc-latm.ts",
                     std::ios::binary);
  CHECK(file.good());
  fixture::Bytes bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  fixture::MemorySource memory(std::move(bytes));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  KirinoMediaCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_media_catalog(raw, &catalog), KIRINO_OK);
  auto *view = kirino_media_catalog_view(catalog);
  bool hevc = false, latm = false;
  for (size_t i = 0; i < view->track_count; ++i) {
    hevc |= view->tracks[i].codec == KIRINO_CODEC_HEVC;
    latm |= view->tracks[i].codec == KIRINO_CODEC_AAC_LATM;
  }
  kirino_media_catalog_release(catalog);
  CHECK(hevc);
  CHECK(latm);
  size_t video = 0, audio = 0;
  for (KirinoPacket *raw_packet = nullptr; kirino_demux_next(raw, &raw_packet) == KIRINO_OK;) {
    Packet packet(raw_packet, kirino_packet_release);
    video += kirino_packet_view(raw_packet)->codec == KIRINO_CODEC_HEVC;
    audio += kirino_packet_view(raw_packet)->codec == KIRINO_CODEC_AAC_LATM;
  }
  // Two seconds at 59.94 Hz, and 48 kHz AAC frames of 1024 samples.
  CHECK_GT(video, 100u);
  CHECK_GT(audio, 80u);
}

void compressed_storage_admission_covers_preparation_and_rejection() {
  struct Admission {
    bool accept = true;
    size_t calls = 0, audio = 0, video = 0;
    uint64_t peak = 0;
  };

  for (const bool accepted : {true, false}) {
    fixture::MemorySource memory(fixture::multiplex(false));
    auto source = memory.source();
    Admission admission;
    admission.accept = accepted;
    KirinoDemuxConfig config{};
    config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
    config.buffer_admission_context = &admission;
    config.buffer_admission = [](void *context, KirinoMediaKind kind, uint64_t projected) {
      auto &value = *static_cast<Admission *>(context);
      ++value.calls;
      value.audio += kind == KIRINO_MEDIA_AUDIO;
      value.video += kind == KIRINO_MEDIA_VIDEO;
      value.peak = std::max(value.peak, projected);
      return value.accept ? KIRINO_OK : KIRINO_LIMIT;
    };
    KirinoDemux *raw = nullptr;
    const auto status = kirino_demux_open(&source, &config, &raw);
    Demux demux(raw, kirino_demux_destroy);
    CHECK_GT(admission.calls, 0);
    CHECK_GT(admission.peak, 0);
    if (!accepted) {
      CHECK_EQ(status, KIRINO_LIMIT);
      CHECK(!demux);
      CHECK_EQ(memory.references, 1);
      continue;
    }
    CHECK_EQ(status, KIRINO_OK);
    size_t packets = 0;
    for (;;) {
      KirinoPacket *packet = nullptr;
      const auto next = kirino_demux_next(demux.get(), &packet);
      Packet owned(packet, kirino_packet_release);
      if (next == KIRINO_END)
        break;
      CHECK_EQ(next, KIRINO_OK);
      CHECK(owned);
      ++packets;
      CHECK_LE(packets, 2000);
    }
    CHECK_GT(packets, 10);
    CHECK_GT(admission.audio, 0);
    CHECK_GT(admission.video, 0);
  }
}

void packaging(size_t size, bool partial) {
  auto bytes = fixture::wrapping(fixture::multiplex(), size);
  if (partial)
    bytes.erase(bytes.begin(), bytes.begin() + 73);
  fixture::MemorySource memory(std::move(bytes));
  auto demux = open(memory);
  size_t packets = 0, new_pid = 0;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(demux.get(), &raw);
    Packet packet(raw, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    CHECK(packet);
    auto *view = kirino_packet_view(packet.get());
    CHECK_EQ(kirino_packet_run(raw)->track.transport.value.ts.service_id, 100);
    CHECK_GT(view->payload_size, 0);
    CHECK_EQ(view->epoch, 0);
    CHECK(kirino_packet_run(raw)->track.transport.value.ts.pid == 0x100 ||
          kirino_packet_run(raw)->track.transport.value.ts.pid == 0x101 ||
          kirino_packet_run(raw)->track.transport.value.ts.pid == 0x300 ||
          kirino_packet_run(raw)->track.transport.value.ts.pid == 0x301);
    if (kirino_packet_run(raw)->track.transport.value.ts.pid == 0x300 ||
        kirino_packet_run(raw)->track.transport.value.ts.pid == 0x301)
      ++new_pid;
    ++packets;
    CHECK_LE(packets, 2000);
  }
  CHECK_GT(packets, 10);
  CHECK_GT(new_pid, 0);
  demux.reset();
  CHECK_EQ(memory.references, 1);
}

void catalogs_reject_foreign_source_and_identity() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto demux = open(memory);
  KirinoCatalog *raw = nullptr;
  CHECK_EQ(kirino_demux_catalog(demux.get(), &raw), KIRINO_OK);
  Catalog catalog(raw, kirino_catalog_release);
  CHECK(!kirino_demux_catalog_changed(demux.get(), raw));
  ++raw->view.observation.source.value;
  CHECK(kirino_demux_catalog_changed(demux.get(), raw));
  --raw->view.observation.source.value;
  auto selected = std::find_if(raw->tracks.begin(), raw->tracks.end(), [&](const auto &track) {
    return track.service.value == raw->view.selected_service.value;
  });
  CHECK(selected != raw->tracks.end());
  ++selected->id.value;
  CHECK(kirino_demux_catalog_changed(demux.get(), raw));
}

void default_pat_order() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto demux = open(memory, 0);
  KirinoCatalog *raw = nullptr;
  CHECK_EQ(kirino_demux_catalog(demux.get(), &raw), KIRINO_OK);
  Catalog catalog(raw, kirino_catalog_release);
  CHECK_EQ(kirino_catalog_view(raw)->services[0].transport.value.ts.service_id, 200);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux.get(), &packet), KIRINO_OK);
  Packet owned(packet, kirino_packet_release);
  CHECK_EQ(kirino_packet_run(packet)->track.transport.value.ts.service_id, 200);
}

void seek_and_retained_outputs() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto demux = open(memory);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux.get(), &packet), KIRINO_OK);
  Packet old(packet, kirino_packet_release);
  auto first = *kirino_packet_view(packet);
  auto first_byte = first.payload[0];
  KirinoCatalog *raw = nullptr;
  CHECK_EQ(kirino_demux_catalog(demux.get(), &raw), KIRINO_OK);
  Catalog catalog(raw, kirino_catalog_release);
  auto *snapshot = kirino_catalog_view(raw);
  auto count = snapshot->track_count;
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(demux.get(), first.pts, &actual), KIRINO_OK);
  CHECK(actual.valid);
  CHECK_EQ(actual.epoch, 1);
  size_t stale = 0;
  for (int n = 0; n < 5; ++n) {
    KirinoPacket *next = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &next), KIRINO_OK);
    if (kirino_packet_view(next)->epoch != 1)
      ++stale;
    kirino_packet_release(next);
  }
  CHECK_EQ(stale, 0);
  demux.reset();
  CHECK_EQ(first.payload[0], first_byte);
  CHECK_EQ(kirino_packet_view(old.get())->epoch, 0);
  CHECK_EQ(kirino_catalog_view(raw)->track_count, count);
  CHECK_GT(count, 0);
  CHECK_EQ(memory.references, 1);
}

void seek_keeps_reacquired_program() {
  fixture::MemorySource memory(acceptance_bytes("byte-seek-vbr.ts"));
  auto demux = open(memory, 1);
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(demux.get(), {4, 1, 0, true}, &actual), KIRINO_OK);
  // A timestamp search probes positions beyond the landing point. Once playback
  // has reacquired the PMT, passing a probe offset must not roll back the catalog.
  bool reacquired = false;
  for (int i = 0; i < 80; ++i) {
    KirinoPacket *raw = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &raw), KIRINO_OK);
    Packet packet(raw, kirino_packet_release);
    KirinoAcquisitionSummary summary{};
    CHECK_EQ(kirino_demux_query_analysis(demux.get(), &summary), KIRINO_OK);
    KirinoMediaCatalog *catalog = nullptr;
    CHECK_EQ(kirino_demux_media_catalog(demux.get(), &catalog), KIRINO_OK);
    const auto observation = kirino_media_catalog_view(catalog)->observation;
    kirino_media_catalog_release(catalog);
    CHECK_EQ(observation.source.value, summary.observation.source.value);
    if (reacquired)
      CHECK_EQ(observation.acquisition_epoch, summary.observation.acquisition_epoch);
    reacquired = observation.acquisition_epoch == summary.observation.acquisition_epoch;
  }
  CHECK(reacquired);
}

void reacquire_program_after_search() {
  for (auto outcome : {KIRINO_OK, KIRINO_LIMIT, KIRINO_CANCELLED}) {
    fixture::MemorySource memory(acceptance_bytes("duration-vbr.ts"));
    auto demux = open(memory, 1);
    KirinoPacket *first = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &first), KIRINO_OK);
    Packet retained(first, kirino_packet_release);
    for (size_t offset = ((memory.position + 187) / 188) * 188; offset + 188 <= memory.bytes.size();
         offset += 188) {
      auto *packet = memory.bytes.data() + offset;
      if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000 || !(packet[1] & 0x40))
        continue;
      size_t payload = (packet[3] & 0x20) ? 5 + size_t(packet[4]) : 4;
      auto *section = packet + payload + packet[payload] + 1;
      const auto length = 3 + ((section[1] & 15) << 8) + section[2];
      section[5] = (section[5] & 0xc1) | 2;
      fixture::Bytes prefix(section, section + length - 4);
      const auto crc = fixture::crc(prefix);
      for (unsigned i = 0; i < 4; ++i)
        section[length - 4 + i] = crc >> (24 - i * 8);
    }
    // A timestamp search can leave FFmpeg with a PMT version from another
    // input position before the sequential observer reacquires the local PMT.
    for (unsigned i = 0; i < demux->format->nb_programs; ++i)
      if (demux->format->programs[i]->program_num == 1)
        demux->format->programs[i]->pmt_version = 1;
    if (outcome == KIRINO_LIMIT)
      demux->config.max_recovery_bytes = 1;
    if (outcome == KIRINO_CANCELLED)
      kirino_demux_cancel(demux.get());
    KirinoPacket *next = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &next), outcome);
    Packet packet(next, kirino_packet_release);
    if (outcome == KIRINO_OK) {
      CHECK(packet);
      CHECK_EQ(kirino_packet_run(next)->track.transport.value.ts.service_id, 1);
      CHECK_GT(kirino_packet_view(next)->payload_size, 0);
      KirinoMediaCatalog *catalog = nullptr;
      CHECK_EQ(kirino_demux_media_catalog(demux.get(), &catalog), KIRINO_OK);
      CHECK_GT(kirino_media_catalog_view(catalog)->track_count, 0);
      kirino_media_catalog_release(catalog);
    } else {
      CHECK_EQ(next, nullptr);
    }
  }
}

void cancel_and_nonseekable() {
  fixture::MemorySource memory(fixture::multiplex(false));
  memory.seekable = false;
  auto demux = open(memory);
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(demux.get(), {0, 1, 0, true}, &actual), KIRINO_UNSUPPORTED);
  kirino_demux_cancel(demux.get());
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux.get(), &packet), KIRINO_CANCELLED);
  CHECK_EQ(packet, nullptr);
}

void missing_metadata_is_bounded() {
  fixture::Bytes bytes(188 * 100, 255);
  for (size_t n = 0; n < bytes.size(); n += 188) {
    bytes[n] = 0x47;
    bytes[n + 1] = 0x1f;
    bytes[n + 2] = 0xff;
    bytes[n + 3] = 0x10;
  }
  fixture::MemorySource memory(std::move(bytes));
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.max_prepare_bytes = 4096;
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &demux), KIRINO_LIMIT);
  CHECK_EQ(demux, nullptr);
  CHECK_LE(memory.position, 4096);
  CHECK_EQ(memory.references, 1);
}

void disconnect_is_not_finite_eof() {
  fixture::MemorySource memory(fixture::multiplex(false));
  memory.finite = false;
  memory.seekable = false;
  auto demux = open(memory);
  auto status = KIRINO_OK;
  size_t frames = 0;
  while (status == KIRINO_OK) {
    KirinoPacket *packet = nullptr;
    status = kirino_demux_next(demux.get(), &packet);
    if (packet)
      ++frames;
    kirino_packet_release(packet);
    CHECK_LE(frames, 2000);
  }
  CHECK_GT(frames, 0);
  CHECK_EQ(status, KIRINO_IO_ERROR);
}

void backward_timestamp_epoch() {
  auto bytes = acceptance_bytes("pts_backward.ts");
  fixture::MemorySource memory(std::move(bytes));
  auto demux = open(memory, 1);
  bool changed = false;
  for (size_t count = 0; count < 2000; ++count) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(demux.get(), &raw);
    Packet packet(raw, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    const auto &view = *kirino_packet_view(raw);
    CHECK_EQ(view.pts.epoch, view.epoch);
    CHECK_EQ(view.dts.epoch, view.epoch);
    const auto &track = kirino_packet_run(raw)->track;
    CHECK_EQ(view.track.source.value, track.id.source.value);
    CHECK_EQ(view.track.value, track.id.value);
    CHECK_EQ(view.service.value, track.service.value);
    CHECK_EQ(view.observation.acquisition_epoch, track.observation.acquisition_epoch);
    CHECK_EQ(view.configuration_revision, track.configuration_revision);
    CHECK_EQ(view.codec, track.codec);
    if (view.epoch > 0)
      changed = true;
  }
  CHECK(changed);
}

void nonzero_physical_origin_preserves_catalog_and_packet_coordinates() {
  constexpr uint64_t origin = 12345678;
  fixture::OffsetSource memory(fixture::multiplex(false), origin);
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  KirinoMediaCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_media_catalog(raw, &catalog), KIRINO_OK);
  auto *view = kirino_media_catalog_view(catalog);
  CHECK_GT(view->track_count, 0);
  for (size_t i = 0; i < view->track_count; ++i)
    CHECK(view->tracks[i].observed_offset >= origin);
  kirino_media_catalog_release(catalog);
  KirinoPacket *first = nullptr;
  CHECK_EQ(kirino_demux_next(raw, &first), KIRINO_OK);
  Packet packet(first, kirino_packet_release);
  CHECK(kirino_packet_view(first)->physical_offset >= int64_t(origin));
  auto target = kirino_packet_view(first)->pts;
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(raw, target, &actual), KIRINO_OK);
  KirinoPacket *next = nullptr;
  CHECK_EQ(kirino_demux_next(raw, &next), KIRINO_OK);
  Packet after(next, kirino_packet_release);
  CHECK(kirino_packet_view(next)->physical_offset >= int64_t(origin));
}

// The changed PMT is announced before the remaining old PES packets arrive.
// The two media segments otherwise contain identical elementary bytes.
fixture::Bytes announced_transition(bool changed) {
  const auto original = fixture::baseline();
  fixture::Bytes result;
  std::array<uint8_t, 8192> counters{};
  auto append = [&](fixture::Bytes packet, unsigned pid) {
    packet[1] = (packet[1] & 0xe0) | ((pid >> 8) & 31);
    packet[2] = pid & 255;
    packet[3] = (packet[3] & 0xf0) | (counters[pid]++ & 15);
    result.insert(result.end(), packet.begin(), packet.end());
  };
  auto psi = [&](unsigned pid, const fixture::Bytes &section) {
    fixture::Bytes packet(188, 255);
    packet[0] = 0x47;
    packet[1] = 0x40;
    packet[3] = 0x10;
    packet[4] = 0;
    std::copy(section.begin(), section.end(), packet.begin() + 5);
    append(std::move(packet), pid);
  };
  const auto count = original.size() / 188;
  for (size_t n = 0; n < count * 2; ++n) {
    const bool announced = changed && n >= count * 3 / 4;
    const bool new_media = changed && n >= count;
    if (n % 20 == 0) {
      psi(0, fixture::pat());
      psi(0x1000, fixture::pmt(100, announced ? 0x300 : 0x100, announced ? 0x301 : 0x101,
                               announced ? 1 : 0));
    }
    const auto at = (n % count) * 188;
    fixture::Bytes packet(original.begin() + at, original.begin() + at + 188);
    const auto pid = ((packet[1] & 31) << 8) | packet[2];
    if (pid == 0x100 || pid == 0x101)
      append(std::move(packet), new_media ? pid + 0x200 : pid);
  }
  return result;
}

size_t count_old_media(fixture::Bytes bytes) {
  fixture::MemorySource memory(std::move(bytes));
  auto demux = open(memory);
  size_t count = 0;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(demux.get(), &raw);
    Packet packet(raw, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    const auto *view = kirino_packet_view(raw);
    if (kirino_packet_run(raw)->track.transport.value.ts.pid == 0x100 ||
        kirino_packet_run(raw)->track.transport.value.ts.pid == 0x101)
      ++count;
  }
  return count;
}

void old_tail_survives_announced_pmt() {
  const auto expected = count_old_media(announced_transition(false)) / 2;
  const auto actual = count_old_media(announced_transition(true));
  if (actual != expected)
    throw std::runtime_error("old PMT tail: expected " + std::to_string(expected) +
                             " packets, received " + std::to_string(actual));
}

void immutable_run_survives_seek_and_demux() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto demux = open(memory);
  KirinoPacket *raw = nullptr;
  CHECK_EQ(kirino_demux_next(demux.get(), &raw), KIRINO_OK);
  Packet packet(raw, kirino_packet_release);
  const auto *run = kirino_packet_run(raw);
  CHECK(run);
  const auto frozen = *run;
  std::vector<uint8_t> configuration;
  if (run->track.codec_config_size)
    configuration.assign(run->track.codec_config,
                         run->track.codec_config + run->track.codec_config_size);
  CHECK_GT(run->run_id, 0);
  CHECK_GT(run->track.id.source.value, 0);
  CHECK_GT(run->track.id.value, 0);
  CHECK_EQ(run->track.codec, kirino_packet_view(raw)->codec);
  KirinoDemuxRunBufferInfo info{};
  CHECK_EQ(kirino_demux_run_buffer_info(demux.get(), run->run_id, &info), KIRINO_OK);
  CHECK_GT(info.configuration_bytes, run->track.codec_config_size);
  CHECK_EQ(
      kirino_demux_set_run_buffer_limit(demux.get(), run->run_id, info.configuration_bytes - 1),
      KIRINO_LIMIT);
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(demux.get(), kirino_packet_view(raw)->pts, &actual), KIRINO_OK);
  KirinoPacket *after = nullptr;
  CHECK_EQ(kirino_demux_next(demux.get(), &after), KIRINO_OK);
  Packet next(after, kirino_packet_release);
  CHECK(kirino_packet_run(after)->run_id != frozen.run_id);
  CHECK_EQ(kirino_packet_run(after)->epoch, 1);
  demux.reset();
  CHECK_EQ(run->run_id, frozen.run_id);
  CHECK_EQ(run->track.id.value, frozen.track.id.value);
  CHECK_EQ(run->observed_offset, frozen.observed_offset);
  CHECK_EQ(run->epoch, frozen.epoch);
  if (!configuration.empty())
    CHECK(std::equal(configuration.begin(), configuration.end(), run->track.codec_config));
}

void scoped_run_end_follows_sealed_tail() {
  fixture::MemorySource memory(announced_transition(true));
  auto demux = open(memory);
  uint64_t old_video = 0;
  size_t old_packets = 0;
  bool requested = false, ended = false, new_video = false;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(demux.get(), &raw);
    Packet packet(raw, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    auto *view = kirino_packet_view(raw);
    const auto *run = kirino_packet_run(raw);
    CHECK(run);
    if (kirino_packet_run(raw)->track.transport.value.ts.pid == 0x100) {
      CHECK(!ended);
      if (old_video)
        CHECK_EQ(run->run_id, old_video);
      old_video = run->run_id;
    }
    if (kirino_packet_run(raw)->track.transport.value.ts.pid == 0x100 ||
        kirino_packet_run(raw)->track.transport.value.ts.pid == 0x101)
      ++old_packets;
    if (kirino_packet_run(raw)->track.transport.value.ts.pid == 0x300) {
      new_video = true;
      CHECK(run->run_id != old_video);
      if (!requested) {
        CHECK_EQ(kirino_demux_seal_run(demux.get(), old_video), KIRINO_OK);
        CHECK_EQ(kirino_demux_seal_run(demux.get(), old_video), KIRINO_OK);
        requested = true;
      }
    }
    KirinoDemuxRunEnd event{};
    for (;;) {
      const auto event_status = kirino_demux_poll_run_end(demux.get(), &event);
      if (event_status == KIRINO_AGAIN)
        break;
      CHECK_EQ(event_status, KIRINO_OK);
      if (event.run_id == old_video) {
        CHECK(requested);
        CHECK(!ended);
        CHECK_EQ(event.reason, KIRINO_RUN_END_PMT_CUTOFF);
        ended = true;
      }
    }
  }
  CHECK(requested);
  CHECK(ended);
  CHECK(new_video);
  CHECK_EQ(old_packets, count_old_media(announced_transition(false)) / 2);
}

void late_ingress_after_explicit_cutoff_is_reported() {
  fixture::MemorySource memory(announced_transition(true));
  auto demux = open(memory);
  uint64_t old_video = 0;
  bool sealed = false;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(demux.get(), &raw);
    Packet packet(raw, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    if (kirino_packet_run(raw)->track.transport.value.ts.pid == 0x100)
      old_video = kirino_packet_run(raw)->run_id;
    if (old_video && !sealed) {
      KirinoDemuxRunBufferInfo info{};
      CHECK_EQ(kirino_demux_run_buffer_info(demux.get(), old_video, &info), KIRINO_OK);
      if (info.retired) {
        CHECK(info.consumed_offset >= 0);
        CHECK_EQ(kirino_demux_seal_run(demux.get(), old_video), KIRINO_OK);
        sealed = true;
      }
    }
    KirinoDemuxRunEnd event{};
    while (kirino_demux_poll_run_end(demux.get(), &event) == KIRINO_OK) {
    }
  }
  CHECK(sealed);
  KirinoDemuxRunBufferInfo info{};
  uint64_t late = 0;
  CHECK_EQ(kirino_demux_retirement_late_bytes(demux.get(), &late), KIRINO_OK);
  CHECK_GT(late, 0);
  // Expired codec owners may leave inventory; cumulative diagnostics survive.
  CHECK_EQ(kirino_demux_run_buffer_info(demux.get(), old_video, &info), KIRINO_INVALID_DATA);
}

fixture::Bytes repeated_transition_input(size_t cycles) {
  const auto segment = announced_transition(true);
  fixture::Bytes result;
  result.reserve(segment.size() * cycles);
  std::array<uint8_t, 8192> counters{};
  for (size_t cycle = 0; cycle < cycles; ++cycle) {
    auto bytes = segment;
    for (size_t at = 0; at < bytes.size(); at += 188) {
      auto *packet = bytes.data() + at;
      const unsigned pid = ((packet[1] & 31) << 8) | packet[2];
      packet[3] = (packet[3] & 0xf0) | (counters[pid]++ & 15);
      if (pid == 0x1000) {
        auto *section = packet + 5;
        const auto length = 3 + ((section[1] & 15) << 8) + section[2];
        auto version = ((section[5] >> 1) & 31) + cycle * 2;
        section[5] = (section[5] & 0xc1) | ((version & 31) << 1);
        fixture::Bytes prefix(section, section + length - 4);
        const auto crc = fixture::crc(prefix);
        for (unsigned i = 0; i < 4; ++i)
          section[length - 4 + i] = crc >> (24 - i * 8);
      }
      if (!(packet[1] & 0x40) || (pid != 0x100 && pid != 0x101 && pid != 0x300 && pid != 0x301))
        continue;
      size_t payload = 4;
      if (packet[3] & 0x20)
        payload += 1 + packet[4];
      if (payload + 19 > 188 || packet[payload] || packet[payload + 1] || packet[payload + 2] != 1)
        continue;
      auto shift = [&](uint8_t *p) {
        uint64_t value = (uint64_t((p[0] >> 1) & 7) << 30) | (uint64_t(p[1]) << 22) |
                         (uint64_t((p[2] >> 1) & 127) << 15) | (uint64_t(p[3]) << 7) | (p[4] >> 1);
        value = (value + cycle * 180000) & ((uint64_t(1) << 33) - 1);
        p[0] = (p[0] & 0xf1) | (((value >> 30) & 7) << 1);
        p[1] = value >> 22;
        p[2] = (((value >> 15) & 127) << 1) | 1;
        p[3] = value >> 7;
        p[4] = ((value & 127) << 1) | 1;
      };
      const auto flags = packet[payload + 7] >> 6;
      if (flags & 2)
        shift(packet + payload + 9);
      if (flags == 3)
        shift(packet + payload + 14);
    }
    result.insert(result.end(), bytes.begin(), bytes.end());
  }
  return result;
}

void repeated_closed_runs_release_inventory_and_stream_slots() {
  fixture::MemorySource memory(repeated_transition_input(140));
  auto demux = open(memory);
  size_t closed = 0, peak = 0, packets = 0;
  for (;;) {
    KirinoPacket *raw = nullptr;
    const auto status = kirino_demux_next(demux.get(), &raw);
    Packet packet(raw, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    if (status != KIRINO_OK)
      throw std::runtime_error("PMT churn status " + std::to_string(status) + " after " +
                               std::to_string(closed) + " closures");
    ++packets;
    const auto kind = kirino_packet_run(raw)->track.kind;
    const auto pid = kirino_packet_run(raw)->track.transport.value.ts.pid;
    const auto count = kirino_demux_run_count(demux.get());
    peak = std::max(peak, count);
    for (size_t i = 0; i < count; ++i) {
      KirinoDemuxRunView run{};
      CHECK_EQ(kirino_demux_run_at(demux.get(), i, &run), KIRINO_OK);
      KirinoDemuxRunBufferInfo info{};
      CHECK_EQ(kirino_demux_run_buffer_info(demux.get(), run.run_id, &info), KIRINO_OK);
      if (info.retired && !info.input_closed && run.track.kind == kind &&
          run.track.transport.value.ts.pid != pid)
        CHECK_EQ(kirino_demux_seal_run(demux.get(), run.run_id), KIRINO_OK);
    }
    KirinoDemuxRunEnd event{};
    while (kirino_demux_poll_run_end(demux.get(), &event) == KIRINO_OK)
      if (event.reason == KIRINO_RUN_END_PMT_CUTOFF)
        ++closed;
  }
  CHECK_GT(packets, 10000);
  CHECK_GT(closed, 256);
  CHECK_LE(peak, 8);
  std::cout << "PASS closed run churn: " << closed << " scoped closures, " << peak
            << " peak live bindings, " << packets << " packets\n";
}

void byte_seek_uses_physical_coordinates() {
  for (auto stride : {188, 192, 204}) {
    fixture::MemorySource memory(fixture::wrapping(fixture::multiplex(false), stride));
    auto d = open(memory);
    const uint64_t target = memory.bytes.size() * 3 / 4;
    KirinoByteSeekResult actual{};
    CHECK_EQ(kirino_demux_seek_byte(d.get(), target, &actual), KIRINO_OK);
    CHECK_EQ(actual.requested_offset, target);
    CHECK(actual.seek_offset <= target);
    KirinoPacket *p = nullptr;
    CHECK_EQ(kirino_demux_next(d.get(), &p), KIRINO_OK);
    Packet packet(p, kirino_packet_release);
    CHECK(kirino_packet_view(p)->physical_offset >= int64_t(actual.seek_offset));
    CHECK_EQ(kirino_packet_view(p)->epoch, 1u);
    CHECK(actual.first_packet_time.valid);
  }
}

void byte_seek_observes_underlying_failure() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto source = memory.source();
  auto original = source.seek;
  source.seek = [](void *p, int64_t, KirinoSeekWhence) {
    auto &s = *static_cast<fixture::MemorySource *>(p);
    ++s.seek_calls;
    return KirinoSeekResult{KIRINO_IO_ERROR, int64_t(s.position)};
  };
  KirinoDemux *raw = nullptr;
  KirinoDemuxConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  // Open through a working source, then reject actual movement.
  source.seek = original;
  CHECK_EQ(kirino_demux_open(&source, &c, &raw), KIRINO_OK);
  Demux d(raw, kirino_demux_destroy);
  memory.seekable = false;
  KirinoByteSeekResult result{};
  CHECK_EQ(kirino_demux_seek_byte(d.get(), 10000, &result), KIRINO_UNSUPPORTED);
  memory.seekable = true;
  memory.fail_seek = true;
  CHECK_EQ(kirino_demux_seek_byte(d.get(), 10000, &result), KIRINO_IO_ERROR);
  fixture::MemorySource other(fixture::multiplex(false));
  auto cancelled = open(other);
  kirino_demux_cancel(cancelled.get());
  CHECK_EQ(kirino_demux_seek_byte(cancelled.get(), 10000, &result), KIRINO_CANCELLED);
}

void byte_seek_rejects_nonlinear_bootstrap() {
  fixture::OffsetSource offset(fixture::multiplex(false), 5000);
  auto source = offset.source();
  KirinoDemux *raw = nullptr;
  KirinoDemuxConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  CHECK_EQ(kirino_demux_open(&source, &c, &raw), KIRINO_OK);
  Demux d(raw, kirino_demux_destroy);
  KirinoByteSeekResult result{};
  CHECK_EQ(kirino_demux_seek_byte(d.get(), 8000, &result), KIRINO_UNSUPPORTED);
}

void byte_seek_bounds_and_cancel() {
  fixture::MemorySource m(acceptance_bytes("byte-seek-vbr.ts"));
  auto source = m.source();
  KirinoDemuxConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  c.max_recovery_bytes = 1;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &c, &raw), KIRINO_OK);
  Demux d(raw, kirino_demux_destroy);
  KirinoByteSeekResult result{};
  auto before = m.read_calls;
  CHECK_EQ(kirino_demux_seek_byte(d.get(), m.bytes.size() / 2, &result), KIRINO_LIMIT);
  CHECK(m.read_calls - before <= 2);
}

void wrapped_packets_and_seeks_share_source_origin() {
  fixture::MemorySource memory(acceptance_bytes("wrap.ts"));
  KirinoAnalysisConfig ac{};
  ac.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  ac.observe_clock = true;
  ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = clock_test::analysis(&ac);
  auto source = memory.source();
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  config.observer = a.get();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  Demux d(raw, kirino_demux_destroy);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(d.get(), &packet), KIRINO_OK);
  Packet owned(packet, kirino_packet_release);
  KirinoRecordingOriginView origin{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &origin), KIRINO_OK);
  CHECK(origin.media_origin.valid);
  const auto pts = kirino_packet_view(packet)->pts;
  const auto seconds = double(pts.value) / pts.timescale;
  const auto start = double(origin.media_origin.value) / origin.media_origin.timescale;
  CHECK(seconds >= start - 0.1 && seconds < start + 1);
  auto target = origin.media_origin;
  target.value += target.timescale;
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(d.get(), target, &actual), KIRINO_OK);
  CHECK(actual.valid);
  CHECK(double(actual.value) / actual.timescale >= start - 0.1);
}

void late_tot_survives_probe_rewind() {
  auto bytes = acceptance_bytes("byte-seek-vbr.ts");
  clock_test::Stream tot;
  tot.utc(5);
  auto at = (bytes.size() * 8 / 10 / 188) * 188;
  bytes.insert(bytes.begin() + at, tot.bytes.begin(), tot.bytes.end());
  fixture::MemorySource memory(std::move(bytes));
  auto source = memory.source();
  KirinoAnalysisConfig ac{};
  ac.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  ac.observe_clock = true;
  ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = clock_test::analysis(&ac);
  KirinoDemuxConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  c.observer = a.get();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &c, &raw), KIRINO_OK);
  Demux d(raw, kirino_demux_destroy);
  KirinoStatus status = KIRINO_OK;
  while (status == KIRINO_OK) {
    KirinoPacket *p = nullptr;
    status = kirino_demux_next(d.get(), &p);
    kirino_packet_release(p);
  }
  CHECK_EQ(status, KIRINO_END);
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &v), KIRINO_OK);
  CHECK(v.estimated_utc.valid);
}

void compressed_track_bitrates_are_opt_in_and_seek_scoped() {
  for (bool enabled : {false, true}) {
    fixture::MemorySource memory(fixture::multiplex(false));
    auto source = memory.source();
    KirinoDemuxConfig config{};
    config.observe_track_bitrates = enabled;
    config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
    KirinoDemux *raw = nullptr;
    CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
    Demux demux(raw, kirino_demux_destroy);
    CHECK_EQ(kirino_demux_track_bitrates(raw, nullptr, 0), 0u);
    bool observed = false;
    for (;;) {
      KirinoPacket *p = nullptr;
      const auto status = kirino_demux_next(raw, &p);
      Packet packet(p, kirino_packet_release);
      if (status == KIRINO_END)
        break;
      CHECK_EQ(status, KIRINO_OK);
      KirinoTrackBitrate rates[KIRINO_MAX_TRACK_BITRATES]{};
      const auto count = kirino_demux_track_bitrates(raw, rates, KIRINO_MAX_TRACK_BITRATES);
      CHECK_EQ(count, kirino_demux_track_bitrates(raw, nullptr, 0));
      if (!enabled)
        CHECK_EQ(count, 0u);
      for (size_t i = 0; i < count; ++i) {
        CHECK_GT(rates[i].payload_bytes, 0u);
        CHECK_GT(rates[i].bits_per_second, 0.0);
        CHECK_GT(rates[i].configuration_revision, 0u);
        CHECK(rates[i].end_us - rates[i].begin_us >= 1000000);
        observed = true;
      }
      if (observed)
        break;
    }
    CHECK_EQ(observed, enabled);
    KirinoTime actual{};
    CHECK_EQ(kirino_demux_seek(raw, {0, 1000000, 0, true}, &actual), KIRINO_OK);
    CHECK_EQ(kirino_demux_track_bitrates(raw, nullptr, 0), 0u);
  }
}

int main() {
  try {
    compressed_track_bitrates_are_opt_in_and_seek_scoped();
    for (auto size : {188, 192, 204})
      packaging(size, false);
    packaging(188, true);
    old_tail_survives_announced_pmt();
    immutable_run_survives_seek_and_demux();
    scoped_run_end_follows_sealed_tail();
    late_ingress_after_explicit_cutoff_is_reported();
    repeated_closed_runs_release_inventory_and_stream_slots();
    wrapped_packets_and_seeks_share_source_origin();
    late_tot_survives_probe_rewind();
    catalogs_reject_foreign_source_and_identity();
    default_pat_order();
    compressed_storage_admission_covers_preparation_and_rejection();
    hevc_and_latm_streams_open();
    byte_seek_rejects_nonlinear_bootstrap();
    byte_seek_bounds_and_cancel();
    byte_seek_uses_physical_coordinates();
    byte_seek_observes_underlying_failure();
    seek_and_retained_outputs();
    seek_keeps_reacquired_program();
    reacquire_program_after_search();
    cancel_and_nonseekable();
    missing_metadata_is_bounded();
    disconnect_is_not_finite_eof();
    backward_timestamp_epoch();
    nonzero_physical_origin_preserves_catalog_and_packet_coordinates();
    std::cout << "PASS demux\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
