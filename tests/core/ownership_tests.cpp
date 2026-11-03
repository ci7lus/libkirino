// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "caption_fixture.hpp"
#include "decode/decoder_internal.hpp"
#include "si_fixture.hpp"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
using namespace caption_fixture;

static AVBufferRef *sentinel(int &resources) {
  auto *data = static_cast<uint8_t *>(std::malloc(1));
  CHECK(data);
  ++resources;
  auto *b = av_buffer_create(
      data, 1,
      [](void *context, uint8_t *p) {
        std::free(p);
        --*static_cast<int *>(context);
      },
      &resources, 0);
  CHECK(b);
  return b;
}

static void retained_outputs() {
  int retained_resources_after_release = 0;
  fixture::MemorySource memory(fixture::baseline());
  auto source = memory.source();
  KirinoDemux *d = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &d), KIRINO_OK);
  KirinoCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(d, &catalog), KIRINO_OK);
  const auto *v = kirino_catalog_view(catalog);
  const KirinoTrackView *track = nullptr;
  for (size_t i = 0; i < v->track_count; ++i)
    if (v->tracks[i].kind == KIRINO_MEDIA_VIDEO)
      track = &v->tracks[i];
  CHECK(track);
  KirinoDecoder *decoder = nullptr;
  CHECK_EQ(kirino_decoder_create(track, nullptr, &decoder, nullptr), KIRINO_OK);
  KirinoFrame *frame = nullptr;
  KirinoPacket *saved = nullptr;
  while (!frame) {
    KirinoPacket *p = nullptr;
    CHECK_EQ(kirino_demux_next(d, &p), KIRINO_OK);
    auto *pv = kirino_packet_view(p);
    if (pv->codec == KIRINO_CODEC_MPEG2VIDEO) {
      CHECK_EQ(kirino_decoder_send(decoder, p), KIRINO_OK);
      auto s = kirino_decoder_receive(decoder, &frame);
      CHECK(s == KIRINO_OK || s == KIRINO_AGAIN);
      if (frame)
        saved = p;
      else
        kirino_packet_release(p);
    } else
      kirino_packet_release(p);
  }
  av_buffer_unref(&frame->native->opaque_ref);
  frame->native->opaque_ref = sentinel(retained_resources_after_release);
  saved->native->opaque_ref = sentinel(retained_resources_after_release);
  kirino_frame_retain(frame);
  kirino_packet_retain(saved);
  kirino_catalog_retain(catalog);
  auto first = kirino_frame_view(frame)->planes[0].data[0];
  auto payload = kirino_packet_view(saved)->payload[0];
  kirino_decoder_destroy(decoder);
  kirino_demux_destroy(d);
  CHECK_EQ(memory.references, 1);
  source.release(source.context);
  CHECK_EQ(memory.references, 0);
  kirino_frame_release(frame);
  kirino_packet_release(saved);
  kirino_catalog_release(catalog);
  CHECK_EQ(kirino_frame_view(frame)->planes[0].data[0], first);
  CHECK_EQ(kirino_packet_view(saved)->payload[0], payload);
  CHECK_GT(kirino_catalog_view(catalog)->track_count, 0);
  CHECK_EQ(retained_resources_after_release, 2);
  kirino_frame_release(frame);
  kirino_packet_release(saved);
  kirino_catalog_release(catalog);
  CHECK_EQ(retained_resources_after_release, 0);

  si_test::Input i;
  i.add(0, si_test::pat());
  i.add(0x100, si_test::pmt());
  i.add(0x11, si_test::sdt());
  KirinoAnalysisConfig config{};
  config.max_input_bytes = 188 * 3;
  auto a = si_test::analysis(&config);
  auto bytes = i.bytes;
  bytes.push_back(0);
  CHECK_EQ(kirino_analysis_feed(a.get(), bytes.data(), bytes.size(), 0), KIRINO_LIMIT);
  auto snap = si_test::snapshot(a.get());
  kirino_si_snapshot_retain(snap.get());
  auto *raw = snap.get();
  snap.reset();
  a.reset();
  CHECK_EQ(kirino_si_snapshot_view(raw)->terminal_status, KIRINO_LIMIT);
  CHECK_EQ(kirino_si_snapshot_view(raw)->service_count, 1);
  CHECK_EQ(kirino_si_snapshot_view(raw)->eit_state, KIRINO_SI_MISSING);
  kirino_si_snapshot_release(raw);
  auto c = create();
  display(c.get());
  auto image = render(c.get());
  kirino_caption_image_retain(image.get());
  auto *im = image.get();
  image.reset();
  c.reset();
  CHECK_GT(kirino_caption_image_view(im)->region_count, 0);
  CHECK(kirino_caption_image_view(im)->regions[0].rgba);
  kirino_caption_image_release(im);
}

static void exception_status() {
  using kirino::api::boundary;
  CHECK_EQ(boundary([] { return KIRINO_END; }), KIRINO_END);
  KirinoStatus cleanup = KIRINO_OK;
  CHECK_EQ(boundary([]() -> KirinoStatus { throw std::bad_alloc(); },
                    [&](KirinoStatus s) noexcept { cleanup = s; }),
           KIRINO_NO_MEMORY);
  CHECK_EQ(cleanup, KIRINO_NO_MEMORY);
  CHECK_EQ(boundary([]() -> KirinoStatus { throw kirino::api::Error{KIRINO_LIMIT}; }),
           KIRINO_LIMIT);
  CHECK_EQ(boundary([]() -> KirinoStatus { throw std::runtime_error("synthetic"); }),
           KIRINO_INVALID_DATA);
}

int main() {
  int failures = 0;
  for (auto &[name, f] : std::vector<std::pair<const char *, void (*)()>>{
           {"retained_outputs", retained_outputs}, {"exception_status", exception_status}}) {
    try {
      f();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &e) {
      ++failures;
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
  }
  return failures ? 1 : 0;
}
