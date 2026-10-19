// SPDX-License-Identifier: MPL-2.0
#include "caption_fixture.hpp"
#include "clock_fixture.hpp"
#include <functional>
#include <iostream>
using namespace caption_fixture;

static void snapshot_survives_read_ahead_reset_destroy() {
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  CHECK_EQ(feed(c.get(), bitmap_statement()), KIRINO_OK);
  KirinoCaptionSelection selection{};
  selection.revision = 17;
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), &selection, {1000, 1000, 0, true}, &raw), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> saved(
      raw, kirino_caption_snapshot_release);
  const auto *v = kirino_caption_snapshot_view(raw);
  CHECK_EQ(v->state, KIRINO_CAPTION_AVAILABLE);
  CHECK_EQ(v->selection_revision, 17);
  CHECK_EQ(v->start.value, 1000);
  CHECK(!v->end.valid);
  const auto serial = v->document_serial;
  const std::string text(v->text, v->text_size);
  CHECK(!text.empty());
  CHECK(!v->text_complete);
  const auto original_pixels = image_bytes(render(c.get()).get());
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x42}), 2000), KIRINO_OK);
  auto future = render(c.get(), 2000);
  kirino_caption_reset(c.get(), 7);
  c.reset();
  CHECK_EQ(v->document_serial, serial);
  CHECK_EQ(std::string(v->text, v->text_size), text);
  CHECK(!v->end.valid);
  KirinoCaptionRenderer *renderer = nullptr;
  CHECK_EQ(kirino_caption_renderer_create(nullptr, &renderer), KIRINO_OK);
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> owned_renderer(
      renderer, kirino_caption_renderer_destroy);
  KirinoCaptionRenderRequest request{};
  request.width = 960;
  request.height = 540;
  request.render_revision = 23;
  KirinoCaptionImage *image = nullptr;
  CHECK_EQ(kirino_caption_snapshot_render(renderer, raw, &request, &image), KIRINO_OK);
  Image owned_image(image, kirino_caption_image_release);
  CHECK_GT(kirino_caption_image_view(image)->region_count, 0);
  CHECK_EQ(kirino_caption_image_view(image)->document_serial, serial);
  CHECK_EQ(kirino_caption_image_view(image)->render_revision, 23);
  CHECK_EQ(image_bytes(image), original_pixels);
}

static void retained_snapshot_limit_recovers_after_release() {
  KirinoCaptionConfig config{};
  KirinoCaptionBudgetConfig limits{};
  limits.max_snapshots = 1;
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(&limits, &budget), KIRINO_OK);
  config.budget = budget;
  auto c = create(&config);
  kirino_caption_budget_release(budget);
  display(c.get());
  KirinoCaptionSelection selection{};
  KirinoCaptionSnapshot *first = nullptr, *second = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), &selection, {1000, 1000, 0, true}, &first), KIRINO_OK);
  CHECK_EQ(kirino_caption_select(c.get(), &selection, {1000, 1000, 0, true}, &second),
           KIRINO_LIMIT);
  CHECK(!second);
  CHECK_EQ(kirino_caption_snapshot_view(first)->state, KIRINO_CAPTION_AVAILABLE);
  kirino_caption_snapshot_release(first);
  CHECK_EQ(kirino_caption_select(c.get(), &selection, {1000, 1000, 0, true}, &second), KIRINO_OK);
  kirino_caption_snapshot_release(second);
}

static void missing_drcs_is_not_complete_text() {
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x1b, 0x28, 0x20, 0x41, 0x21})), KIRINO_OK);
  KirinoCaptionSnapshot *s = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &s), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> owned(
      s, kirino_caption_snapshot_release);
  CHECK_EQ(kirino_caption_snapshot_view(s)->state, KIRINO_CAPTION_AVAILABLE);
  CHECK(!kirino_caption_snapshot_view(s)->text_complete);
  for (bool missing : {false, true}) {
    auto utf8 = create();
    CHECK_EQ(feed(utf8.get(), group(0, {0, 1, 0, 'j', 'p', 'n', 0x84, 0, 0, 0})), KIRINO_OK);
    CHECK_EQ(
        feed(utf8.get(), statement(missing ? Bytes{0xee, 0xb0, 0x80} : Bytes{0xe3, 0x80, 0x93})),
        KIRINO_OK);
    KirinoCaptionSnapshot *text = nullptr;
    CHECK_EQ(kirino_caption_select(utf8.get(), nullptr, {1000, 1000, 0, true}, &text), KIRINO_OK);
    std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> owned_text(
        text, kirino_caption_snapshot_release);
    CHECK_EQ(kirino_caption_snapshot_view(text)->text_complete, !missing);
    CHECK_EQ(std::string(kirino_caption_snapshot_view(text)->text,
                         kirino_caption_snapshot_view(text)->text_size),
             "〓");
  }
}

static void independent_plane_language_state() {
  for (auto plane : {KIRINO_CAPTION_PLANE_CAPTION, KIRINO_CAPTION_PLANE_SUPERIMPOSE}) {
    KirinoCaptionConfig config{};
    config.plane = plane;
    config.source = {7};
    config.observation = {{7}, 3};
    config.component = {{7}, 88};
    auto c = create(&config);
    auto packet = [&](Bytes b, int64_t time = 1000) {
      if (plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE)
        b[0] = 0x81;
      return feed(c.get(), b, time);
    };
    CHECK_EQ(packet(group(0, {0, 2, 0, 'j', 'p', 'n', 0x80, 0x80, 'e', 'n', 'g', 0x80, 0, 0, 0})),
             KIRINO_OK);
    CHECK_EQ(packet(statement({0x0e, 0x41}, 1)), KIRINO_OK);
    CHECK_EQ(packet(statement({0x0e, 0x42}, 5)), KIRINO_OK);
    auto select = [&](uint8_t tag, int64_t time = 1000) {
      KirinoCaptionSelection selection{};
      selection.component = config.component;
      selection.plane = plane;
      selection.has_language_tag = true;
      selection.language_tag = tag;
      KirinoCaptionSnapshot *s = nullptr;
      CHECK_EQ(kirino_caption_select(c.get(), &selection, {time, 1000, 0, true}, &s), KIRINO_OK);
      return std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)>(
          s, kirino_caption_snapshot_release);
    };
    auto japanese = select(0), english = select(4), missing = select(1);
    const auto &j = *kirino_caption_snapshot_view(japanese.get());
    const auto &e = *kirino_caption_snapshot_view(english.get());
    CHECK_EQ(j.state, KIRINO_CAPTION_AVAILABLE);
    CHECK_EQ(e.state, KIRINO_CAPTION_AVAILABLE);
    CHECK_EQ(j.plane, plane);
    CHECK_EQ(e.component.value, 88);
    CHECK_EQ(e.observation.acquisition_epoch, 3);
    CHECK_EQ(j.language, 0x6a706e);
    CHECK_EQ(e.language, 0x656e67);
    CHECK_EQ(e.language_tag, 4);
    CHECK(e.management_observed);
    CHECK_EQ(e.language_count, 2);
    CHECK_EQ(e.languages[0].tag, 0);
    CHECK_EQ(e.languages[1].tag, 4);
    CHECK_EQ(e.languages[1].language, 0x656e67);
    CHECK(std::string(j.text, j.text_size) != std::string(e.text, e.text_size));
    CHECK_EQ(kirino_caption_snapshot_view(missing.get())->state, KIRINO_CAPTION_PENDING);
    CHECK_EQ(packet(statement({0x0c}, 5), 2000), KIRINO_OK);
    auto cleared = select(4, 2000);
    CHECK_EQ(kirino_caption_snapshot_view(cleared.get())->state, KIRINO_CAPTION_ABSENT);
    CHECK_EQ(kirino_caption_snapshot_view(english.get())->state, KIRINO_CAPTION_AVAILABLE);
    CHECK_GT(kirino_caption_image_view(render(c.get()).get())->region_count, 0);
  }
}

static void superimpose_free_real_offset_and_midnight() {
  auto analysis = clock_test::analysis_clock();
  clock_test::Stream stream;
  stream.headers();
  stream.pcr(900000);
  auto packet_offset = stream.pes(904500);
  stream.utc(1);
  stream.pcr(909000);
  si_test::feed(analysis.get(), stream);
  auto clocks = clock_test::snapshot_clock(analysis.get());
  const auto &view = *kirino_clock_snapshot_view(clocks.get());
  CHECK_EQ(view.point_count, 1);
  KirinoClockPublication *publication = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &publication), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> owned_clock(
      publication, kirino_clock_publication_release);
  KirinoCaptionConfig config{};
  config.plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE;
  config.source = view.observation.source;
  config.observation = view.observation;
  config.component = {config.source, 99};
  auto c = create(&config);
  auto admit = [&](Bytes bytes, const KirinoCaptionFeedClock *clock = nullptr) {
    bytes[0] = 0x81;
    KirinoPacket packet;
    packet.view.codec = KIRINO_CODEC_ARIB_CAPTION;
    packet.view.payload = bytes.data();
    packet.view.payload_size = bytes.size();
    packet.view.physical_offset = int64_t(packet_offset);
    return kirino_caption_feed_at(c.get(), &packet, clock);
  };
  auto state_at = [&](int64_t ms) {
    KirinoCaptionSnapshot *s = nullptr;
    CHECK_EQ(kirino_caption_select(c.get(), nullptr, {ms, 1000, 0, true}, &s), KIRINO_OK);
    return std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)>(
        s, kirino_caption_snapshot_release);
  };
  CHECK_EQ(admit(management()), KIRINO_OK);
  CHECK_EQ(admit(statement()), KIRINO_OK);
  CHECK_EQ(kirino_caption_snapshot_view(state_at(11000).get())->state, KIRINO_CAPTION_PENDING);
  KirinoCaptionFeedClock clock{};
  clock.observation = config.observation;
  clock.physical_offset = int64_t(packet_offset);
  clock.detection_time = {10050, 1000, 0, true};
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  auto free = state_at(11000);
  CHECK_EQ(kirino_caption_snapshot_view(free.get())->start.value, 10050);
  CHECK_EQ(kirino_caption_snapshot_view(free.get())->time_basis, KIRINO_CAPTION_TIME_OBSERVATION);
  kirino_caption_reset(c.get(), 0);
  CHECK_EQ(admit(management()), KIRINO_OK);
  auto timed = statement();
  Bytes body(timed.begin() + 8, timed.end() - 2);
  body[0] = 0x40;
  body.insert(body.begin() + 1, {0x09, 0, 0x02, 0, 0});
  clock.anchor = view.points[0].stamp;
  clock.publication = publication;
  CHECK_EQ(admit(group(1, body), &clock), KIRINO_OK);
  CHECK_EQ(kirino_caption_snapshot_view(state_at(11200).get())->state, KIRINO_CAPTION_PENDING);
  clock_test::Stream continuation;
  continuation.cc = stream.cc;
  continuation.pcr(1350000);
  si_test::feed(analysis.get(), continuation, stream.bytes.size());
  KirinoClockPublication *updated = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &updated), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> latest(
      updated, kirino_clock_publication_release);
  clock.publication = updated;
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  auto real = state_at(11200);
  CHECK_EQ(kirino_caption_snapshot_view(real.get())->state, KIRINO_CAPTION_AVAILABLE);
  CHECK_EQ(kirino_caption_snapshot_view(real.get())->start.value, 11100);
  CHECK_EQ(kirino_caption_snapshot_view(real.get())->start_lower.value, 10000);
  CHECK_EQ(kirino_caption_snapshot_view(real.get())->time_basis, KIRINO_CAPTION_TIME_BROADCAST);
  kirino_caption_reset(c.get(), 0);
  auto m = management();
  Bytes management_body(m.begin() + 8, m.end() - 2);
  management_body[0] = 0x80;
  management_body.insert(management_body.begin() + 1, {0, 0, 0x02, 0, 0});
  CHECK_EQ(admit(group(0, management_body)), KIRINO_OK);
  body[0] = 0x80;
  CHECK_EQ(admit(group(1, body), &clock), KIRINO_OK);
  auto offset = state_at(13200);
  CHECK_EQ(kirino_caption_snapshot_view(offset.get())->start.value, 13100);
  body[3] = 0x60;
  CHECK_EQ(admit(group(1, body), &clock), KIRINO_INVALID_DATA);
  clock_test::Stream night;
  night.headers();
  night.pcr(900000);
  packet_offset = night.pes(904500);
  auto midnight = si_test::tot();
  midnight[5] = 0x23;
  midnight[6] = 0x59;
  midnight[7] = 0x59;
  midnight.resize(midnight.size() - 4);
  si_test::checksum(midnight);
  night.add(0x14, midnight);
  night.pcr(909000);
  night.pcr(1350000);
  auto night_analysis = clock_test::analysis_clock();
  si_test::feed(night_analysis.get(), night);
  auto night_clocks = clock_test::snapshot_clock(night_analysis.get());
  const auto &night_view = *kirino_clock_snapshot_view(night_clocks.get());
  KirinoClockPublication *night_pub = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(night_analysis.get(), &night_pub), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> night_owner(
      night_pub, kirino_clock_publication_release);
  auto foreign = clock;
  foreign.publication = night_pub;
  CHECK_EQ(kirino_caption_update_clock(c.get(), &foreign), KIRINO_CANCELLED);
  config.source = night_view.observation.source;
  config.observation = night_view.observation;
  config.component.source = config.source;
  c = create(&config);
  CHECK_EQ(admit(management()), KIRINO_OK);
  clock.observation = config.observation;
  clock.physical_offset = int64_t(packet_offset);
  clock.anchor = night_view.points[0].stamp;
  clock.publication = night_pub;
  body[0] = 0x40;
  body[1] = body[2] = body[3] = 0;
  CHECK_EQ(admit(group(1, body), &clock), KIRINO_OK);
  auto midnight_caption = state_at(11200);
  CHECK_EQ(kirino_caption_snapshot_view(midnight_caption.get())->state, KIRINO_CAPTION_AVAILABLE);
  CHECK_EQ(kirino_caption_snapshot_view(midnight_caption.get())->start.value, 11100);
}

static void advance_reclaims_unselected_language_history() {
  KirinoCaptionConfig config{};
  config.max_captions = 3;
  auto c = create(&config);
  CHECK_EQ(
      feed(c.get(), group(0, {0, 2, 0, 'j', 'p', 'n', 0x80, 0x80, 'e', 'n', 'g', 0x80, 0, 0, 0})),
      KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x41}, 1), 1000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x42}, 5), 1000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x43}, 5), 2000), KIRINO_OK);
  auto current = render(c.get(), 2000);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x44}, 5), 3000), KIRINO_OK);
}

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
  CHECK_EQ(raster_at(c.get(), {1000, 1000, 0, true}, 100000, 100000, &out), KIRINO_LIMIT);
  CHECK(!out);
  config = {};
  config.max_image_bytes = 4;
  c = create(&config);
  display(c.get());
  CHECK_EQ(raster_at(c.get(), {1000, 1000, 0, true}, 960, 540, &out), KIRINO_LIMIT);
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
      CHECK_EQ(kirino_caption_feed_at(c.get(), p, nullptr), KIRINO_OK);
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
           {"snapshot_survives_read_ahead_reset_destroy",
            snapshot_survives_read_ahead_reset_destroy},
           {"retained_snapshot_limit_recovers_after_release",
            retained_snapshot_limit_recovers_after_release},
           {"missing_drcs_is_not_complete_text", missing_drcs_is_not_complete_text},
           {"independent_plane_language_state", independent_plane_language_state},
           {"superimpose_free_real_offset_and_midnight", superimpose_free_real_offset_and_midnight},
           {"advance_reclaims_unselected_language_history",
            advance_reclaims_unselected_language_history},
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
