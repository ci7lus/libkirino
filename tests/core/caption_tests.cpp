// SPDX-License-Identifier: MPL-2.0
#include "caption_fixture.hpp"
#include <functional>
#include <iostream>
using namespace caption_fixture;

static void timeline_ownership() {
  auto c = create();
  auto empty = render(c.get());
  CHECK_EQ(kirino_caption_image_view(empty.get())->region_count, 0);
  display(c.get());
  auto before = render(c.get(), 999);
  CHECK_EQ(kirino_caption_image_view(before.get())->region_count, 0);
  CHECK_EQ(feed(c.get(), statement({0x0c}), 2000), KIRINO_OK);
  auto image = render(c.get(), 1000);
  auto *v = kirino_caption_image_view(image.get());
  CHECK_GT(v->region_count, 0);
  CHECK_EQ(v->start.value, 1000);
  CHECK(v->end.valid);
  CHECK_EQ(v->end.value, 2000);
  auto &r = v->regions[0];
  CHECK_GT(r.x, 0);
  CHECK_GT(r.y, 0);
  CHECK_GT(r.size, 0);
  auto original = r.rgba[0];
  auto small = render(c.get(), 1000, 480, 270);
  auto *s = kirino_caption_image_view(small.get());
  CHECK_GT(s->region_count, 0);
  CHECK_LE(s->regions[0].width, r.width);
  CHECK_EQ(r.rgba[0], original);
  CHECK_EQ(kirino_caption_image_view(render(c.get(), 2000).get())->region_count, 0);
  kirino_caption_reset(c.get(), 7);
  auto reset = render(c.get(), 3000, 960, 540, 7);
  CHECK_EQ(kirino_caption_image_view(reset.get())->epoch, 7);
  CHECK_EQ(kirino_caption_image_view(reset.get())->region_count, 0);
  CHECK_EQ(feed(c.get(), statement()), KIRINO_CANCELLED);
  kirino_caption_image_retain(image.get());
  auto *saved = image.get();
  image.reset();
  c.reset();
  CHECK_GT(kirino_caption_image_view(saved)->region_count, 0);
  CHECK_EQ(kirino_caption_image_view(saved)->regions[0].rgba[0], original);
  kirino_caption_image_release(saved);
}

static void malformed_and_fragments() {
  auto c = create();
  display(c.get());
  auto bad = statement();
  bad.pop_back();
  CHECK_EQ(feed(c.get(), bad), KIRINO_INVALID_DATA);
  bad = statement();
  bad.back() ^= 1;
  CHECK_EQ(feed(c.get(), bad), KIRINO_INVALID_DATA);
  CHECK_GT(kirino_caption_image_view(render(c.get()).get())->region_count, 0);
  auto whole = statement();
  Bytes body(whole.begin() + 8, whole.end() - 2);
  auto cut = body.size() / 2;
  CHECK_EQ(feed(c.get(), group(1, {body.begin(), body.begin() + cut}, 0, 0, 1), 1500), KIRINO_OK);
  CHECK_EQ(feed(c.get(), group(1, {body.begin() + cut, body.end()}, 0, 1, 1), 1500), KIRINO_OK);
  CHECK_GT(kirino_caption_image_view(render(c.get(), 1500).get())->region_count, 0);
  CHECK_EQ(feed(c.get(), statement({0x0c}), 2000), KIRINO_OK);
  CHECK_EQ(kirino_caption_image_view(render(c.get(), 2000).get())->region_count, 0);
}

static void language_and_drcs() {
  auto c = create();
  auto m = group(0, {0, 2, 0x60, 'j', 'p', 'n', 0x80, 0, 'e', 'n', 'g', 0x80, 0, 0, 0});
  CHECK_EQ(feed(c.get(), m), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({}, 1)), KIRINO_OK);
  CHECK_EQ(kirino_caption_image_view(render(c.get()).get())->region_count, 0);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x41}, 4)), KIRINO_OK);
  auto image = render(c.get());
  CHECK_GT(kirino_caption_image_view(image.get())->region_count, 0);
  CHECK_EQ(kirino_caption_image_view(image.get())->language, 0x6a706e);
  Bytes drcs{1, 0x41, 0x21, 1, 0, 0, 8, 8, 255, 255, 255, 255, 255, 255, 255, 255};
  Bytes text{0x1b, 0x28, 0x20, 0x41, 0x21};
  Bytes units{0x1f, 0x30, 0, 0, uint8_t(drcs.size())};
  units.insert(units.end(), drcs.begin(), drcs.end());
  units.insert(units.end(), {0x1f, 0x20, 0, 0, uint8_t(text.size())});
  units.insert(units.end(), text.begin(), text.end());
  Bytes b{0, 0, 0, uint8_t(units.size())};
  b.insert(b.end(), units.begin(), units.end());
  CHECK_EQ(feed(c.get(), group(4, b), 2000), KIRINO_OK);
  CHECK_GT(kirino_caption_image_view(render(c.get(), 2000).get())->region_count, 0);
}

static void colors_and_premultiplication() {
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x1c, 0x44, 0x44, 0x90, 0x20, 0x44, 0x90, 0x52, 0x0e, 0x41})),
           KIRINO_OK);
  auto image = render(c.get());
  auto *v = kirino_caption_image_view(image.get());
  CHECK_GT(v->region_count, 0);
  size_t translucent = 0;
  for (size_t n = 0; n < v->region_count; ++n) {
    auto &r = v->regions[n];
    for (int y = 0; y < r.height; ++y)
      for (int x = 0; x < r.width; ++x) {
        auto *p = r.rgba + y * r.stride + x * 4;
        CHECK_LE(p[0], p[3]);
        CHECK_LE(p[1], p[3]);
        CHECK_LE(p[2], p[3]);
        if (p[3] > 0 && p[3] < 255 && p[0] > 0)
          ++translucent;
      }
  }
  CHECK_GT(translucent, 0);
}

static void limits() {
  KirinoCaptionConfig config{};
  config.max_input_bytes = 10;
  auto c = create(&config);
  CHECK_EQ(feed(c.get(), management()), KIRINO_LIMIT);
  config = {};
  config.max_captions = 1;
  c = create(&config);
  display(c.get());
  CHECK_EQ(feed(c.get(), statement(), 2000), KIRINO_LIMIT);
  KirinoCaptionImage *out = nullptr;
  CHECK_EQ(kirino_caption_render(c.get(), {1000, 1000, 0, true}, 100000, 100000, &out),
           KIRINO_LIMIT);
  CHECK(!out);
  config = {};
  config.max_image_bytes = 4;
  c = create(&config);
  display(c.get());
  CHECK_EQ(kirino_caption_render(c.get(), {1000, 1000, 0, true}, 960, 540, &out), KIRINO_LIMIT);
  CHECK(!out);
}

static void clear_releases_history() {
  KirinoCaptionConfig config{};
  config.max_captions = 2;
  auto c = create(&config);
  display(c.get());
  CHECK_EQ(feed(c.get(), statement({0x0c}), 2000), KIRINO_OK);
  CHECK_EQ(kirino_caption_image_view(render(c.get(), 2000).get())->region_count, 0);
  CHECK_EQ(feed(c.get(), statement(), 3000), KIRINO_OK);
}

static void partial_context_limit() {
  KirinoCaptionConfig config{};
  config.max_retained_bytes = 32;
  auto c = create(&config);
  CHECK_EQ(feed(c.get(), group(1, {0, 0, 0}, 0, 0, 1)), KIRINO_LIMIT);
}

static void replacement_fragment_time() {
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  auto whole = statement();
  Bytes body(whole.begin() + 8, whole.end() - 2);
  auto cut = body.size() / 2;
  auto first = group(1, {body.begin(), body.begin() + cut}, 0, 0, 1);
  CHECK_EQ(feed(c.get(), first, 1000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), group(1, {body.begin(), body.begin() + cut}, 1, 0, 1), 2000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), group(1, {body.begin() + cut, body.end()}, 1, 1, 1), 2000), KIRINO_OK);
  auto image = render(c.get(), 2000);
  CHECK_EQ(kirino_caption_image_view(image.get())->start.value, 2000);
}

static void oversized_character() {
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x9b, '9', '9', '9', '9', '9', ';', '9', '9', '9', '9', '9',
                                    0x20, 0x57, 0x0e, 0x41})),
           KIRINO_LIMIT);
  CHECK_EQ(feed(c.get(), statement(), 2000), KIRINO_OK);
  CHECK_GT(kirino_caption_image_view(render(c.get(), 2000).get())->region_count, 0);
}

static void demux_payload(bool superimpose) {
  auto source = fixture::baseline();
  Bytes ts;
  std::array<uint8_t, 8192> counters{};
  auto packet = [&](unsigned pid, bool first, const Bytes &payload) {
    CHECK_LE(payload.size(), 182);
    Bytes p(188, 0xff);
    p[0] = 0x47;
    p[1] = uint8_t((pid >> 8) | (first ? 0x40 : 0));
    p[2] = pid;
    p[3] = 0x30 | (counters[pid]++ & 15);
    size_t adaptation = 183 - payload.size();
    p[4] = adaptation;
    if (adaptation)
      p[5] = 0;
    std::copy(payload.begin(), payload.end(), p.begin() + 5 + adaptation);
    ts.insert(ts.end(), p.begin(), p.end());
  };
  auto psi = [&](unsigned pid, Bytes b) {
    b.insert(b.begin(), 0);
    packet(pid, true, b);
  };
  auto pes = [&](Bytes payload) {
    Bytes b{0, 0, 1, uint8_t(superimpose ? 0xbf : 0xbd)};
    fixture::word(b, payload.size() + (superimpose ? 0 : 8));
    if (superimpose) {
      payload[0] = 0x81;
    } else {
      b.insert(b.end(), {0x80, 0x80, 5});
      uint64_t pts = 90000;
      b.insert(b.end(), {uint8_t(0x21 | ((pts >> 29) & 14)), uint8_t(pts >> 22),
                         uint8_t((pts >> 14) | 1), uint8_t(pts >> 7), uint8_t((pts << 1) | 1)});
    }
    b.insert(b.end(), payload.begin(), payload.end());
    packet(0x120, true, b);
  };
  for (size_t offset = 0; offset < source.size(); offset += 188) {
    unsigned pid = ((source[offset + 1] & 31) << 8) | source[offset + 2];
    if (pid == 0) {
      Bytes b;
      fixture::word(b, 1);
      fixture::word(b, 0xf000);
      psi(0, fixture::section(0, 1, 0, b));
    } else if (pid == 0x1000) {
      Bytes b;
      fixture::word(b, 0xe100);
      fixture::word(b, 0xf000);
      b.insert(b.end(), {2,
                         0xe1,
                         0,
                         0xf0,
                         0,
                         0x0f,
                         0xe1,
                         1,
                         0xf0,
                         0,
                         6,
                         0xe1,
                         0x20,
                         0xf0,
                         8,
                         0x52,
                         1,
                         uint8_t(superimpose ? 0x38 : 0x30),
                         0xfd,
                         3,
                         0,
                         8,
                         uint8_t(superimpose ? 0x3c : 0x3d)});
      psi(0x1000, fixture::section(2, 1, 0, b));
      if (counters[0x120] == 0) {
        pes(management());
        pes(statement());
      }
    } else
      ts.insert(ts.end(), source.begin() + offset, source.begin() + offset + 188);
  }
  fixture::MemorySource memory(std::move(ts));
  auto input = memory.source();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&input, nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> d(raw, kirino_demux_destroy);
  KirinoMediaCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_media_catalog(raw, &catalog), KIRINO_OK);
  std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> owned_catalog(
      catalog, kirino_media_catalog_release);
  const auto &tracks = *kirino_media_catalog_view(catalog);
  auto track = std::find_if(tracks.tracks, tracks.tracks + tracks.track_count,
                            [](const auto &t) { return t.ts.pid == 0x120; });
  CHECK(track != tracks.tracks + tracks.track_count);
  CHECK_EQ(track->caption_plane,
           superimpose ? KIRINO_CAPTION_PLANE_SUPERIMPOSE : KIRINO_CAPTION_PLANE_CAPTION);
  CHECK(track->has_caption_timing);
  CHECK_EQ(track->caption_timing, superimpose ? 0 : 1);
  CHECK_EQ(track->id.source.value, tracks.source.value);
  auto c = create();
  size_t captions = 0;
  for (;;) {
    KirinoPacket *p = nullptr;
    auto status = kirino_demux_next(d.get(), &p);
    std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> owned(p, kirino_packet_release);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    const auto *v = kirino_packet_view(p);
    if (v->codec != KIRINO_CODEC_ARIB_CAPTION)
      continue;
    CHECK_EQ(v->track_id, 0x120);
    CHECK_EQ(v->pts.valid, !superimpose);
    if (!superimpose)
      CHECK_EQ(v->pts.value * 1000 / v->pts.timescale, 1000);
    auto expected = captions ? statement() : management();
    if (superimpose)
      expected[0] = 0x81;
    CHECK_EQ(v->payload_size, expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), v->payload));
    if (!superimpose)
      CHECK_EQ(kirino_caption_feed(c.get(), p), KIRINO_OK);
    ++captions;
  }
  CHECK_EQ(captions, 2);
  if (!superimpose)
    CHECK_GT(kirino_caption_image_view(render(c.get()).get())->region_count, 0);
}

static void public_demux_payload() { demux_payload(false); }

static void superimpose_demux_without_pts() { demux_payload(true); }

int main() {
  int failures = 0;
  for (auto &[name, test] : std::vector<std::pair<const char *, std::function<void()>>>{
           {"timeline_ownership", timeline_ownership},
           {"malformed_fragments", malformed_and_fragments},
           {"language_drcs", language_and_drcs},
           {"premultiplication", colors_and_premultiplication},
           {"limits", limits},
           {"public_demux_payload", public_demux_payload},
           {"superimpose_demux_without_pts", superimpose_demux_without_pts},
           {"clear_releases_history", clear_releases_history},
           {"partial_context_limit", partial_context_limit},
           {"replacement_fragment_time", replacement_fragment_time},
           {"oversized_character", oversized_character}}) {
    try {
      test();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &e) {
      ++failures;
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
  }
  return failures ? 1 : 0;
}
