// SPDX-License-Identifier: MPL-2.0
#include "kirino/demux.h"
#include "ts_fixture.hpp"
#include <iostream>
#include <memory>
using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;

Demux open(fixture::MemorySource &memory, uint16_t service = 100) {
  auto source = memory.source();
  KirinoDemux *demux = nullptr;
  KirinoDemuxConfig config{};
  config.service_id = service;
  CHECK_EQ(kirino_demux_open(&source, &config, &demux), KIRINO_OK);
  CHECK(demux);
  return {demux, kirino_demux_destroy};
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
    CHECK_EQ(view->service_id, 100);
    CHECK_GT(view->payload_size, 0);
    CHECK_EQ(view->epoch, 0);
    CHECK(view->track_id == 0x100 || view->track_id == 0x101 || view->track_id == 0x300 ||
          view->track_id == 0x301);
    if (view->track_id == 0x300 || view->track_id == 0x301)
      ++new_pid;
    ++packets;
    CHECK_LE(packets, 2000);
  }
  CHECK_GT(packets, 10);
  CHECK_GT(new_pid, 0);
  demux.reset();
  CHECK_EQ(memory.references, 1);
}

void default_pat_order() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto demux = open(memory, 0);
  KirinoCatalog *raw = nullptr;
  CHECK_EQ(kirino_demux_catalog(demux.get(), &raw), KIRINO_OK);
  Catalog catalog(raw, kirino_catalog_release);
  CHECK_EQ(kirino_catalog_view(raw)->selected_service_id, 200);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux.get(), &packet), KIRINO_OK);
  Packet owned(packet, kirino_packet_release);
  CHECK_EQ(kirino_packet_view(packet)->service_id, 200);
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
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/acceptance/pts_backward.ts",
                     std::ios::binary);
  CHECK(file.good());
  fixture::Bytes bytes{std::istreambuf_iterator<char>(file), {}};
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
  config.service_id = 100;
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

int main() {
  try {
    for (auto size : {188, 192, 204})
      packaging(size, false);
    packaging(188, true);
    default_pat_order();
    seek_and_retained_outputs();
    cancel_and_nonseekable();
    missing_metadata_is_bounded();
    disconnect_is_not_finite_eof();
    backward_timestamp_epoch();
    nonzero_physical_origin_preserves_catalog_and_packet_coordinates();
    std::cout << "PASS demux 11\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
