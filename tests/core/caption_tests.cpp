// SPDX-License-Identifier: MPL-2.0
#include "caption/caption_internal.hpp"
#include "caption_fixture.hpp"
#include "clock_fixture.hpp"
#include "mmt/sample.hpp"
#include "timing/clock_map.hpp"
#include <functional>
#include <future>
#include <iostream>
using namespace caption_fixture;

static void content_cursor_tracks_boundaries_without_snapshot_capacity() {
  KirinoCaptionBudgetConfig limits{1u << 20, 1, 1u << 20, 1};
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(&limits, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owned(
      budget, kirino_caption_budget_release);
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.budget = budget;
  auto c = create(&config);
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement(), 1250), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0c}), 1750), KIRINO_OK);
  KirinoCaptionMetadataReservation *held = nullptr;
  CHECK_EQ(kirino_caption_budget_reserve_metadata(budget, 1, &held), KIRINO_OK);
  auto cursor = [&](int64_t at) {
    KirinoCaptionContentCursor out{};
    CHECK_EQ(kirino_caption_content_cursor(c.get(), nullptr, {at, 1000, 0, true}, &out), KIRINO_OK);
    return out;
  };
  auto before = cursor(1000);
  CHECK_EQ(before.state, KIRINO_CAPTION_ABSENT);
  CHECK(before.next_change.valid);
  CHECK_EQ(before.next_change.value, 1250);
  auto current = cursor(1250);
  CHECK_EQ(current.state, KIRINO_CAPTION_AVAILABLE);
  CHECK_EQ(current.next_change.value, 1750);
  for (int n = 0; n < 20; ++n) {
    CHECK_EQ(kirino_caption_advance(c.get(), {1250 + n, 1000, 0, true}), KIRINO_OK);
    CHECK_EQ(cursor(1250 + n).revision, current.revision);
    KirinoCaptionFeedClock clock{};
    clock.detection_time = {1250 + n, 1000, 0, true};
    CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
    CHECK_EQ(cursor(1250 + n).revision, current.revision);
  }
  auto clear = cursor(1750);
  CHECK_EQ(clear.state, KIRINO_CAPTION_ABSENT);
  CHECK(!clear.next_change.valid);
  CHECK_EQ(kirino_caption_advance(c.get(), {1750, 1000, 0, true}), KIRINO_OK);
  CHECK(cursor(1750).revision != current.revision);
  CHECK_EQ(kirino_caption_budget_usage(budget).snapshots, 1u);
  kirino_caption_metadata_reservation_release(held);
  kirino_caption_reset(c.get(), 2);
  KirinoCaptionContentCursor reset{};
  CHECK_EQ(kirino_caption_content_cursor(c.get(), nullptr, {0, 1000, 2, true}, &reset), KIRINO_OK);
  CHECK(reset.revision != clear.revision);
  CHECK_EQ(reset.state, KIRINO_CAPTION_UNOBSERVED);
  CHECK_EQ(kirino_caption_content_cursor(c.get(), nullptr, {0, 1000, 0, true}, &reset),
           KIRINO_CANCELLED);
}

static void content_cursor_includes_timed_end_and_selection_scope() {
  auto c = create();
  display(c.get());
  // A bounded duration is decoded by TIME followed by a wait count.
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x41, 0x9d, 0x20, 0x45}), 1500), KIRINO_OK);
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1500, 1000, 0, true}, &raw), KIRINO_OK);
  auto end = kirino_caption_snapshot_view(raw)->end;
  CHECK(end.valid);
  CHECK_GT(end.value, 1500);
  KirinoCaptionContentCursor cursor{};
  CHECK_EQ(kirino_caption_content_cursor(c.get(), nullptr, {1500, 1000, 0, true}, &cursor),
           KIRINO_OK);
  CHECK(cursor.next_change.valid);
  CHECK_EQ(cursor.next_change.value, end.value);
  CHECK_EQ(kirino_caption_content_cursor(c.get(), nullptr, end, &cursor), KIRINO_OK);
  CHECK_EQ(cursor.state, KIRINO_CAPTION_ABSENT);
  CHECK(!cursor.next_change.valid);
  KirinoCaptionSelection selection{};
  selection.has_language_tag = true;
  selection.language_tag = 4;
  CHECK_EQ(kirino_caption_content_cursor(c.get(), &selection, {1500, 1000, 0, true}, &cursor),
           KIRINO_OK);
  CHECK_EQ(cursor.state, KIRINO_CAPTION_PENDING);
  CHECK(!cursor.next_change.valid);
  selection.language_tag = 8;
  CHECK_EQ(kirino_caption_content_cursor(c.get(), &selection, {1500, 1000, 0, true}, &cursor),
           KIRINO_INVALID_DATA);
  kirino_caption_snapshot_release(raw);
}

static void metadata_and_native_snapshots_share_one_budget() {
  KirinoCaptionBudgetConfig limits{1u << 20, 1, 1u << 20, 1};
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(&limits, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owned(
      budget, kirino_caption_budget_release);
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.budget = budget;
  auto caption = create(&config);
  display(caption.get());
  const auto before = kirino_caption_budget_usage(budget);
  KirinoCaptionSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_caption_select(caption.get(), nullptr, {1000, 1000, 0, true}, &snapshot),
           KIRINO_OK);
  KirinoCaptionMetadataReservation *metadata = nullptr;
  CHECK_EQ(kirino_caption_budget_reserve_metadata(budget, 128, &metadata), KIRINO_LIMIT);
  CHECK(!metadata);
  kirino_caption_snapshot_release(snapshot);
  CHECK_EQ(kirino_caption_budget_reserve_metadata(budget, 128, &metadata), KIRINO_OK);
  CHECK(metadata);
  auto usage = kirino_caption_budget_usage(budget);
  CHECK_EQ(usage.snapshots, 1u);
  CHECK(usage.document_bytes >= before.document_bytes + 128);
  snapshot = nullptr;
  CHECK_EQ(kirino_caption_select(caption.get(), nullptr, {1000, 1000, 0, true}, &snapshot),
           KIRINO_LIMIT);
  CHECK(!snapshot);
  kirino_caption_metadata_reservation_release(metadata);
  usage = kirino_caption_budget_usage(budget);
  CHECK_EQ(usage.snapshots, 0u);
  CHECK_EQ(usage.document_bytes, before.document_bytes);
  CHECK_EQ(kirino_caption_budget_reserve_metadata(budget, SIZE_MAX, &metadata),
           KIRINO_INVALID_DATA);
  CHECK(!metadata);
  CHECK_EQ(kirino_caption_budget_reserve_metadata(nullptr, 0, &metadata), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_caption_budget_reserve_metadata(budget, 128, &metadata), KIRINO_OK);
  caption.reset();
  owned.reset();
  kirino_caption_metadata_reservation_release(metadata);
}

static void msz_alphanumerics_fit_cell() {
  for (const char *family : {"Hiragino Sans", "Hiragino Maru Gothic ProN"}) {
    for (int scale : {1, 2}) {
      for (uint8_t glyph : Bytes{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '%', 'W'}) {
        auto c = create();
        CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
        CHECK_EQ(feed(c.get(), statement({0x1c, 0x44, 0x44, 0x0e, 0x89, 0x86, glyph, 0x20})),
                 KIRINO_OK);
        KirinoCaptionSnapshot *s = nullptr;
        CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &s), KIRINO_OK);
        std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
            s, kirino_caption_snapshot_release);
        CHECK_EQ(std::string(s->view.text, s->view.text_size), std::string(1, char(glyph)) + " ");
        const auto &caption = *s->document->caption;
        const auto &ch = caption.regions[0].chars[0];
        CHECK_EQ(ch.char_horizontal_scale, 0.5f);
        CHECK_EQ(ch.char_vertical_scale, 1.0f);
        aribcaption::Context context;
        aribcaption::Renderer renderer(context);
        CHECK(renderer.Initialize());
        CHECK(renderer.SetDefaultFontFamily({family}, true));
        // Keep the trailing cell clear so its background cannot hide overflow.
        renderer.SetForceNoBackground(true);
        renderer.SetForceStrokeText(false);
        CHECK(renderer.SetFrameSize(960 * scale, 540 * scale));
        CHECK(renderer.AppendCaption(caption));
        aribcaption::RenderResult result;
        CHECK_EQ(renderer.Render(1000, result), aribcaption::RenderStatus::kGotImage);
        int left = INT32_MAX, right = -1;
        for (const auto &image : result.images)
          for (int y = 0; y < image.height; ++y)
            for (int x = 0; x < image.width; ++x) {
              const auto *p = image.bitmap.data() + y * image.stride + x * 4;
              if (p[0] < 30 && p[1] > 100 && p[2] > 100) {
                left = std::min(left, x + image.dst_x);
                right = std::max(right, x + image.dst_x);
              }
            }
        CHECK_GT(right, left);
        if (left < ch.x * scale || right >= (ch.x + ch.section_width()) * scale)
          throw std::runtime_error(std::string(family) + " MSZ " + char(glyph) +
                                   " scale=" + std::to_string(scale) +
                                   " ink=" + std::to_string(left) + ".." + std::to_string(right) +
                                   " exceeds cell=" + std::to_string(ch.x * scale) + ".." +
                                   std::to_string((ch.x + ch.section_width()) * scale - 1));
      }
    }
  }
}

static void same_snapshot_4k_and_video_raster() {
  auto c = create();
  display(c.get());
  KirinoCaptionSnapshot *s = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &s), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      s, kirino_caption_snapshot_release);
  KirinoCaptionRenderer *r = nullptr;
  CHECK_EQ(kirino_caption_renderer_create(nullptr, &r), KIRINO_OK);
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
      r, kirino_caption_renderer_destroy);
  std::vector<Image> retained;
  for (auto size : {std::pair{3840, 2160}, {1440, 1080}, {3840, 2160}}) {
    KirinoCaptionRenderRequest request{};
    request.width = size.first;
    request.height = size.second;
    KirinoCaptionImage *image = nullptr;
    CHECK_EQ(kirino_caption_snapshot_render(r, s, &request, &image), KIRINO_OK);
    retained.emplace_back(image, kirino_caption_image_release);
    auto *v = kirino_caption_image_view(image);
    CHECK_EQ(v->width, size.first);
    CHECK_EQ(v->height, size.second);
    CHECK_GT(v->region_count, 0);
    for (size_t n = 0; n < v->region_count; ++n)
      for (size_t p = 0; p < v->regions[n].size; p += 4) {
        const auto *pixel = v->regions[n].rgba + p;
        CHECK(pixel[0] <= pixel[3]);
        CHECK(pixel[1] <= pixel[3]);
        CHECK(pixel[2] <= pixel[3]);
      }
  }
  CHECK_EQ(image_bytes(retained[0].get()), image_bytes(retained[2].get()));
  CHECK_EQ(kirino_caption_image_view(retained[0].get())->document_serial,
           kirino_caption_snapshot_view(s)->document_serial);
  KirinoCaptionRenderRequest request{};
  request.width = 3840;
  request.height = 2160;
  request.video_x = 480;
  request.video_y = 0;
  request.video_width = 2880;
  request.video_height = 2160;
  KirinoCaptionImage *image = nullptr;
  CHECK_EQ(kirino_caption_snapshot_render(r, s, &request, &image), KIRINO_OK);
  Image letterbox(image, kirino_caption_image_release);
  const auto &a = kirino_caption_image_view(retained[0].get())->regions[0];
  const auto &b = kirino_caption_image_view(image)->regions[0];
  CHECK_GT(b.x, a.x);
  CHECK(b.width < a.width);
}

static void canvas_limits_and_overflow() {
  auto c = create();
  display(c.get());
  KirinoCaptionSnapshot *s = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &s), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      s, kirino_caption_snapshot_release);
  KirinoCaptionRenderer *r = nullptr;
  CHECK_EQ(kirino_caption_renderer_create(nullptr, &r), KIRINO_OK);
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
      r, kirino_caption_renderer_destroy);
  for (auto size :
       {std::pair{0, 540}, {-1, 540}, {INT32_MAX, INT32_MAX}, {8193, 1}, {8192, 8192}}) {
    KirinoCaptionRenderRequest request{};
    request.width = size.first;
    request.height = size.second;
    KirinoCaptionImage *image = nullptr;
    CHECK(kirino_caption_snapshot_render(r, s, &request, &image) != KIRINO_OK);
    CHECK(!image);
  }
  {
    // BS8K captions render at the full 7680 x 4320 video resolution.
    KirinoCaptionRenderRequest request{};
    request.width = 7680;
    request.height = 4320;
    KirinoCaptionImage *image = nullptr;
    CHECK_EQ(kirino_caption_snapshot_render(r, s, &request, &image), KIRINO_OK);
    Image full(image, kirino_caption_image_release);
    CHECK(full);
  }
  KirinoCaptionRenderRequest request{};
  request.width = 960;
  request.height = 540;
  request.video_x = INT32_MAX;
  request.video_width = INT32_MAX;
  request.video_height = 540;
  KirinoCaptionImage *image = nullptr;
  CHECK_EQ(kirino_caption_snapshot_render(r, s, &request, &image), KIRINO_INVALID_DATA);
  CHECK(!image);
}

static void font_priority_and_default_restore() {
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x41, 0x42})), KIRINO_OK);
  KirinoCaptionSnapshot *s = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &s), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      s, kirino_caption_snapshot_release);
  KirinoCaptionRenderer *r = nullptr;
  CHECK_EQ(kirino_caption_renderer_create(nullptr, &r), KIRINO_OK);
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
      r, kirino_caption_renderer_destroy);
  auto draw = [&] {
    KirinoCaptionRenderRequest q{};
    q.width = 960;
    q.height = 540;
    KirinoCaptionImage *i = nullptr;
    auto status = kirino_caption_snapshot_render(r, s, &q, &i);
    CHECK_EQ(status, KIRINO_OK);
    return Image(i, kirino_caption_image_release);
  };
  auto original = draw();
  const char *available[] = {"Hiragino Maru Gothic ProN"};
  KirinoCaptionFonts fonts{};
  fonts.common = {available, 1};
  CHECK_EQ(kirino_caption_renderer_set_fonts(r, &fonts), KIRINO_OK);
  auto expected = draw();
  const char *missing[] = {"Kirino-Deliberately-Missing-Family", "Hiragino Maru Gothic ProN"};
  fonts.common = {missing, 2};
  CHECK_EQ(kirino_caption_renderer_set_fonts(r, &fonts), KIRINO_OK);
  auto fallback = draw();
  CHECK_GT(kirino_caption_image_view(fallback.get())->missing_font_families, 0);
  CHECK_EQ(image_bytes(expected.get()), image_bytes(fallback.get()));
  CHECK_EQ(kirino_caption_renderer_set_fonts(r, nullptr), KIRINO_OK);
  auto restored = draw();
  CHECK_EQ(image_bytes(original.get()), image_bytes(restored.get()));
  const char *generic[] = {"sans-serif"};
  fonts.common = {generic, 1};
  CHECK_EQ(kirino_caption_renderer_set_fonts(r, &fonts), KIRINO_OK);
  auto alias = draw();
  CHECK_GT(kirino_caption_image_view(alias.get())->region_count, 0);
}

static void shared_4k_budget_overlap() {
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(nullptr, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owned(
      budget, kirino_caption_budget_release);
  std::vector<Caption> producers;
  using Snapshot =
      std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)>;
  std::vector<Snapshot> snapshots;
  Bytes text;
  for (unsigned y = 0; y < 10; ++y) {
    text.insert(text.end(), {0x1c, uint8_t(0x40 + y), 0x40, 0x0e});
    for (unsigned x = 0; x < 30; ++x)
      text.push_back(0x41);
  }
  for (auto plane : {KIRINO_CAPTION_PLANE_CAPTION, KIRINO_CAPTION_PLANE_SUPERIMPOSE}) {
    KirinoCaptionConfig config{};
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
    config.budget = budget;
    config.plane = plane;
    producers.push_back(create(&config));
    auto m = management(), b = statement(text);
    if (plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE)
      m[0] = b[0] = 0x81;
    CHECK_EQ(feed(producers.back().get(), m), KIRINO_OK);
    CHECK_EQ(feed(producers.back().get(), b), KIRINO_OK);
    KirinoCaptionSnapshot *s = nullptr;
    CHECK_EQ(kirino_caption_select(producers.back().get(), nullptr, {1000, 1000, 0, true}, &s),
             KIRINO_OK);
    snapshots.emplace_back(s, kirino_caption_snapshot_release);
  }
  std::vector<Image> images;
  for (unsigned pass = 0; pass < 4; ++pass) {
    auto draw = [&](size_t plane) {
      KirinoCaptionRenderer *r = nullptr;
      CHECK_EQ(kirino_caption_renderer_create(nullptr, &r), KIRINO_OK);
      std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
          r, kirino_caption_renderer_destroy);
      KirinoCaptionRenderRequest request{};
      request.width = pass == 1 ? 1440 : 3840;
      request.height = pass == 1 ? 1080 : 2160;
      KirinoCaptionImage *i = nullptr;
      CHECK_EQ(kirino_caption_snapshot_render(r, snapshots[plane].get(), &request, &i), KIRINO_OK);
      Image image(i, kirino_caption_image_release);
      CHECK_GT(image_bytes(i).size(), 1000000u);
      return image;
    };
    auto first = std::async(std::launch::async, draw, 0),
         second = std::async(std::launch::async, draw, 1);
    images.push_back(first.get());
    images.push_back(second.get());
  }
  auto usage = kirino_caption_budget_usage(budget);
  CHECK_EQ(usage.images, 8u);
  CHECK(usage.peak_image_bytes <= 512 * 1024 * 1024u);
  std::cout << "BUDGET document=" << usage.peak_document_bytes
            << " image=" << usage.peak_image_bytes << " retained=" << usage.image_bytes
            << " images=" << usage.peak_images << "\n";
  images.clear();
  snapshots.clear();
  producers.clear();
  usage = kirino_caption_budget_usage(budget);
  CHECK_EQ(usage.document_bytes, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.snapshots, 0u);
}

static void font_fallback_rechecks_priority_per_glyph() {
  auto draw = [](bool prefix) {
    auto c = create();
    CHECK_EQ(feed(c.get(), group(0, {0, 1, 0, 'j', 'p', 'n', 0x84, 0, 0, 0})), KIRINO_OK);
    Bytes text;
    if (prefix)
      text = {0x1c, 0x40, 0x40, 0xe6, 0x97, 0xa5};
    text.insert(text.end(), {0x1c, 0x44, 0x44, 0xce, 0xb2});
    CHECK_EQ(feed(c.get(), statement(text)), KIRINO_OK);
    KirinoCaptionSnapshot *s = nullptr;
    CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &s), KIRINO_OK);
    std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
        s, kirino_caption_snapshot_release);
    const char *families[] = {"Zapf Dingbats", "Arial", "Hiragino Sans"};
    KirinoCaptionRenderConfig config{};
    config.fonts.common = {families, 3};
    KirinoCaptionRenderer *r = nullptr;
    CHECK_EQ(kirino_caption_renderer_create(&config, &r), KIRINO_OK);
    std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
        r, kirino_caption_renderer_destroy);
    KirinoCaptionRenderRequest q{};
    q.width = 960;
    q.height = 540;
    KirinoCaptionImage *i = nullptr;
    CHECK_EQ(kirino_caption_snapshot_render(r, s, &q, &i), KIRINO_OK);
    return Image(i, kirino_caption_image_release);
  };
  auto expected = draw(false), after_kanji = draw(true);
  auto &a = *kirino_caption_image_view(expected.get()),
       &b = *kirino_caption_image_view(after_kanji.get());
  CHECK_EQ(a.region_count, 1u);
  CHECK_EQ(b.region_count, 2u);
  CHECK_EQ(a.regions[0].size, b.regions[1].size);
  CHECK(std::equal(a.regions[0].rgba, a.regions[0].rgba + a.regions[0].size, b.regions[1].rgba));
}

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
  CHECK_EQ(kirino_caption_advance(c.get(), {2000, 1000, 0, true}), KIRINO_OK);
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
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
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

static void ten_thousand_document_updates_keep_retained_pixels() {
  KirinoCaptionBudgetConfig limits{1u << 20, 2, 64u << 20, 2};
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(&limits, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owned(
      budget, kirino_caption_budget_release);
  {
    KirinoCaptionConfig config{};
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
    config.budget = budget;
    auto c = create(&config);
    display(c.get());
    KirinoCaptionSnapshot *first = nullptr;
    CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 0, true}, &first), KIRINO_OK);
    std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> retained(
        first, kirino_caption_snapshot_release);
    auto image = render(c.get());
    auto pixels = image_bytes(image.get());
    uint64_t serial = kirino_caption_snapshot_view(first)->document_serial;
    for (int64_t n = 1; n <= 10000; ++n) {
      const int64_t time = 1000 + n;
      CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, uint8_t(0x41 + n % 26)}), time), KIRINO_OK);
      CHECK_EQ(kirino_caption_advance(c.get(), {time, 1000, 0, true}), KIRINO_OK);
      KirinoCaptionSnapshot *next = nullptr;
      CHECK_EQ(kirino_caption_select(c.get(), nullptr, {time, 1000, 0, true}, &next), KIRINO_OK);
      CHECK_GT(kirino_caption_snapshot_view(next)->document_serial, serial);
      serial = kirino_caption_snapshot_view(next)->document_serial;
      kirino_caption_snapshot_release(next);
    }
    CHECK_EQ(image_bytes(image.get()), pixels);
    auto usage = kirino_caption_budget_usage(budget);
    CHECK(usage.peak_document_bytes <= limits.max_document_bytes);
    CHECK(usage.peak_snapshots <= limits.max_snapshots);
    CHECK(usage.peak_image_bytes <= limits.max_image_bytes);
    CHECK(usage.peak_images <= limits.max_images);
  }
  auto usage = kirino_caption_budget_usage(budget);
  CHECK_EQ(usage.document_bytes, 0u);
  CHECK_EQ(usage.snapshots, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
  CHECK_EQ(usage.images, 0u);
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
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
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
    KirinoCaptionRenderer *renderer = nullptr;
    CHECK_EQ(kirino_caption_renderer_create(nullptr, &renderer), KIRINO_OK);
    KirinoCaptionRenderRequest request{};
    request.width = 3840;
    request.height = 2160;
    KirinoCaptionImage *rendered = nullptr;
    auto status = kirino_caption_snapshot_render(renderer, english.get(), &request, &rendered);
    kirino_caption_renderer_destroy(renderer);
    CHECK_EQ(status, KIRINO_OK);
    Image english_image(rendered, kirino_caption_image_release);
    CHECK_GT(kirino_caption_image_view(rendered)->region_count, 0);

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

static void superimpose_pending_clock_recovers_without_reset() {
  auto analysis = clock_test::analysis_clock();
  clock_test::Stream stream;
  stream.headers();
  stream.pcr(900000);
  auto offset = stream.pes(904500);
  stream.utc(1);
  stream.pcr(909000);
  si_test::feed(analysis.get(), stream);
  auto clocks = clock_test::snapshot_clock(analysis.get());
  const auto &view = *kirino_clock_snapshot_view(clocks.get());
  KirinoClockPublication *publication = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &publication), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> owned(
      publication, kirino_clock_publication_release);
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(nullptr, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> budget_owner(
      budget, kirino_caption_budget_release);
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.budget = budget;
  config.plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE;
  config.source = view.observation.source;
  config.observation = view.observation;
  config.component = {config.source, 99};
  config.max_captions = 2;
  auto c = create(&config);
  auto admit = [&](Bytes bytes, int64_t physical, const KirinoCaptionFeedClock *clock = nullptr) {
    bytes[0] = 0x81;
    KirinoPacket packet;
    packet.view.codec = KIRINO_CODEC_ARIB_CAPTION;
    packet.view.payload = bytes.data();
    packet.view.payload_size = bytes.size();
    packet.view.physical_offset = physical;
    return kirino_caption_feed_at(c.get(), &packet, clock);
  };
  CHECK_EQ(admit(management(), 0), KIRINO_OK);
  CHECK_EQ(admit(statement(), 1), KIRINO_OK);
  CHECK_EQ(admit(statement(), 2), KIRINO_OK);
  auto before = kirino_caption_budget_usage(budget).document_bytes;
  KirinoCaptionFeedClock clock{};
  clock.observation = config.observation;
  clock.physical_offset = int64_t(offset);
  clock.publication = publication;
  clock.detection_time = {10050, 1000, 0, true};
  CHECK_EQ(admit(statement(), int64_t(offset), &clock), KIRINO_OK);
  auto usage = kirino_caption_budget_usage(budget);
  CHECK_EQ(usage.discarded_pending_statements, 2u);
  CHECK(usage.document_bytes < before);
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  CHECK_EQ(kirino_caption_budget_usage(budget).discarded_pending_statements, 2u);
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {11000, 1000, 0, true}, &raw), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      raw, kirino_caption_snapshot_release);
  CHECK_EQ(kirino_caption_snapshot_view(raw)->state, KIRINO_CAPTION_AVAILABLE);
  CHECK_EQ(kirino_caption_snapshot_view(raw)->start.value, 10050);
  snapshot.reset();
  kirino_caption_reset(c.get(), 0);
  CHECK_EQ(admit(management(), 0), KIRINO_OK);
  auto floor = *publication->observation_floor;
  CHECK_EQ(admit(statement(), int64_t(floor)), KIRINO_OK);
  CHECK_EQ(admit(statement(), -1), KIRINO_OK);
  auto pending_clock = clock;
  pending_clock.physical_offset = -99;
  pending_clock.detection_time = {};
  CHECK_EQ(kirino_caption_update_clock(c.get(), &pending_clock), KIRINO_OK);
  CHECK_EQ(kirino_caption_budget_usage(budget).discarded_pending_statements, 2u);
  CHECK_EQ(admit(statement(), int64_t(offset), &clock), KIRINO_LIMIT);
}

static void superimpose_late_anchor_remains_owned() {
  auto analysis = clock_test::analysis_clock();
  clock_test::Stream stream;
  stream.headers();
  stream.pcr(900000);
  auto offset = stream.pes(904500);
  stream.utc(1);
  stream.pcr(909000);
  si_test::feed(analysis.get(), stream);
  auto clocks = clock_test::snapshot_clock(analysis.get());
  const auto &view = *kirino_clock_snapshot_view(clocks.get());
  KirinoClockPublication *publication = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &publication), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> owned(
      publication, kirino_clock_publication_release);
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE;
  config.source = view.observation.source;
  config.observation = view.observation;
  config.component = {config.source, 99};
  config.max_captions = 1;
  auto c = create(&config);
  auto admit = [&](Bytes bytes, const KirinoCaptionFeedClock *feed_clock = nullptr) {
    bytes[0] = 0x81;
    KirinoPacket packet;
    packet.view.codec = KIRINO_CODEC_ARIB_CAPTION;
    packet.view.payload = bytes.data();
    packet.view.payload_size = bytes.size();
    packet.view.physical_offset = int64_t(offset);
    return kirino_caption_feed_at(c.get(), &packet, feed_clock);
  };
  CHECK_EQ(admit(management()), KIRINO_OK);
  auto data = statement();
  Bytes body(data.begin() + 8, data.end() - 2);
  body[0] = 0x40;
  body.insert(body.begin() + 1, {0x09, 0, 0x02, 0, 0});
  CHECK_EQ(admit(group(1, body)), KIRINO_OK);
  KirinoCaptionFeedClock clock{};
  clock.observation = config.observation;
  clock.physical_offset = int64_t(offset);
  clock.publication = publication;
  clock.anchor = view.points[0].stamp;
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  clock_test::Stream continuation;
  continuation.cc = stream.cc;
  for (uint64_t n = 1; n <= 40; ++n)
    continuation.pcr(909000 + n * 9000);
  si_test::feed(analysis.get(), continuation, stream.bytes.size());
  KirinoClockPublication *updated = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &updated), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> latest(
      updated, kirino_clock_publication_release);
  clock.publication = updated;
  clock.physical_offset += 188;
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {11200, 1000, 0, true}, &raw), KIRINO_OK);
  std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
      raw, kirino_caption_snapshot_release);
  CHECK_EQ(kirino_caption_snapshot_view(raw)->state, KIRINO_CAPTION_AVAILABLE);
  snapshot.reset();
  kirino_caption_reset(c.get(), 0);
  CHECK_EQ(admit(management()), KIRINO_OK);
  CHECK_EQ(admit(group(1, body)), KIRINO_OK);
  clock.physical_offset = int64_t(offset);
  clock.publication = publication;
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  KirinoClockPublication evicted;
  evicted.observation = publication->observation;
  evicted.journal = publication->journal;
  evicted.first_serial = publication->last_serial + 1;
  evicted.last_serial = evicted.first_serial;
  evicted.intervals = publication->intervals;
  clock.publication = &evicted;
  CHECK_EQ(kirino_caption_update_clock(c.get(), &clock), KIRINO_OK);
  clock.detection_time = {12000, 1000, 0, true};
  CHECK_EQ(admit(statement(), &clock), KIRINO_OK);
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
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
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
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.max_captions = 3;
  auto c = create(&config);
  CHECK_EQ(
      feed(c.get(), group(0, {0, 2, 0, 'j', 'p', 'n', 0x80, 0x80, 'e', 'n', 'g', 0x80, 0, 0, 0})),
      KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x41}, 1), 1000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x42}, 5), 1000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x43}, 5), 2000), KIRINO_OK);
  auto current = render(c.get(), 2000);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x44}, 5), 3000), KIRINO_LIMIT);
  CHECK_EQ(kirino_caption_advance(c.get(), {2000, 1000, 0, true}), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0e, 0x44}, 5), 3000), KIRINO_OK);
}

static void future_selection_preserves_current_documents() {
  for (auto plane : {KIRINO_CAPTION_PLANE_CAPTION, KIRINO_CAPTION_PLANE_SUPERIMPOSE}) {
    KirinoCaptionConfig config{};
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
    config.plane = plane;
    auto c = create(&config);
    auto packet = [&](Bytes bytes, int64_t pts) {
      if (plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE)
        bytes[0] = 0x81;
      CHECK_EQ(feed(c.get(), bytes, pts), KIRINO_OK);
    };
    auto select = [&](uint8_t tag, int64_t pts) {
      KirinoCaptionSelection selection{};
      selection.has_language_tag = true;
      selection.language_tag = tag;
      KirinoCaptionSnapshot *raw = nullptr;
      CHECK_EQ(kirino_caption_select(c.get(), &selection, {pts, 1000, 0, true}, &raw), KIRINO_OK);
      return std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)>(
          raw, kirino_caption_snapshot_release);
    };
    packet(group(0, {0, 2, 0, 'j', 'p', 'n', 0x80, 0x80, 'e', 'n', 'g', 0x80, 0, 0, 0}), 1000);
    packet(statement({0x0c, 0x0e, 0x41}, 1), 1000);
    packet(statement({0x0c, 0x0e, 0x42}, 5), 1000);
    auto saved = select(0, 1000);
    const auto serial = kirino_caption_snapshot_view(saved.get())->document_serial;
    packet(statement({0x0c, 0x0e, 0x43}, 1), 2000);
    packet(statement({0x0c}, 5), 2500);
    auto future = select(0, 3000);
    CHECK_EQ(kirino_caption_snapshot_view(future.get())->start.value, 2000);
    for (uint8_t tag : {0, 4}) {
      auto current = select(tag, 1500);
      const auto &view = *kirino_caption_snapshot_view(current.get());
      if (view.start.value != 1000)
        throw std::runtime_error("current caption start expected 1000, got " +
                                 std::to_string(view.start.value));
      CHECK_EQ(view.state, KIRINO_CAPTION_AVAILABLE);
      CHECK_EQ(view.language, tag == 0 ? 0x6a706eu : 0x656e67u);
      CHECK_EQ(std::string(view.text, view.text_size), tag == 0 ? "Ａ" : "Ｂ");
      CHECK_EQ(view.end.value, tag == 0 ? 2000 : 2500);
    }
    CHECK_EQ(kirino_caption_snapshot_view(saved.get())->document_serial, serial);
    CHECK_EQ(std::string(kirino_caption_snapshot_view(saved.get())->text,
                         kirino_caption_snapshot_view(saved.get())->text_size),
             "Ａ");
    CHECK(!kirino_caption_snapshot_view(saved.get())->end.valid);
  }
}

static void future_selection_cannot_reclaim_document_capacity() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.max_captions = 2;
  auto c = create(&config);
  display(c.get());
  CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, 0x42}), 2000), KIRINO_OK);
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {3000, 1000, 0, true}, &raw), KIRINO_OK);
  kirino_caption_snapshot_release(raw);
  const auto status = feed(c.get(), statement({0x0c, 0x0e, 0x43}), 3000);
  if (status != KIRINO_LIMIT)
    throw std::runtime_error("future selection must preserve document capacity, "
                             "expected LIMIT, got " +
                             std::to_string(status));
  CHECK_EQ(kirino_caption_advance(c.get(), {2000, 1000, 0, true}), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, 0x43}), 3000), KIRINO_OK);
}

static void clock_watermark_rejects_invalid_stale_and_backward_times() {
  auto c = create();
  display(c.get());
  CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, 0x42}), 2000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, 0x43}), 3000), KIRINO_OK);
  CHECK_EQ(kirino_caption_advance(nullptr, {4000, 1000, 0, true}), KIRINO_INVALID_DATA);
  for (auto time : {KirinoTime{4000, 1000, 0, false}, KirinoTime{4000, 0, 0, true},
                    KirinoTime{4000, -1, 0, true}, KirinoTime{INT64_MAX, 1, 0, true}})
    CHECK_EQ(kirino_caption_advance(c.get(), time), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_caption_advance(c.get(), {4000, 1000, 7, true}), KIRINO_CANCELLED);
  auto before = render(c.get(), 1000);
  CHECK_EQ(kirino_caption_image_view(before.get())->start.value, 1000);
  CHECK_EQ(kirino_caption_advance(c.get(), {2000001, 1000000, 0, true}), KIRINO_OK);
  CHECK_EQ(kirino_caption_advance(c.get(), {2000, 1000, 0, true}), KIRINO_CANCELLED);
  CHECK_EQ(kirino_caption_advance(c.get(), {4000002, 2000000, 0, true}), KIRINO_OK);
  CHECK_EQ(kirino_caption_advance(c.get(), {4000, 1000, 0, false}), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_caption_advance(c.get(), {4000, 1000, 7, true}), KIRINO_CANCELLED);
  auto current = render(c.get(), 2500);
  CHECK_EQ(kirino_caption_image_view(current.get())->start.value, 2000);
  kirino_caption_reset(c.get(), 7);
  CHECK_EQ(feed(c.get(), management(), 1000, 7), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement(), 1000, 7), KIRINO_OK);
  CHECK_EQ(kirino_caption_advance(c.get(), {1000, 1000, 7, true}), KIRINO_OK);
  CHECK_EQ(kirino_caption_advance(c.get(), {4000, 1000, 0, true}), KIRINO_CANCELLED);
  auto reset = render(c.get(), 1000, 960, 540, 7);
  CHECK_GT(kirino_caption_image_view(reset.get())->region_count, 0);
}

static void non_destructive_selection_respects_document_byte_limits() {
  for (bool shared_limit : {false, true}) {
    KirinoCaptionBudgetConfig limits{};
    limits.max_document_bytes = shared_limit ? 32768 : 1u << 20;
    KirinoCaptionBudget *budget = nullptr;
    CHECK_EQ(kirino_caption_budget_create(&limits, &budget), KIRINO_OK);
    std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owner(
        budget, kirino_caption_budget_release);
    KirinoCaptionConfig config{};
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
    config.budget = budget;
    config.max_captions = 128;
    config.max_retained_bytes = shared_limit ? 1u << 20 : 32768;
    auto c = create(&config);
    display(c.get());
    int64_t last = 1000;
    KirinoStatus status = KIRINO_OK;
    for (int64_t n = 1; n < 127 && status == KIRINO_OK; ++n) {
      status = feed(c.get(), statement({0x0c, 0x0e, 0x42}), 1000 + n);
      if (status == KIRINO_OK)
        last = 1000 + n;
    }
    CHECK_EQ(status, KIRINO_LIMIT);
    CHECK_GT(last, 1000);
    const auto bytes = kirino_caption_budget_usage(budget).document_bytes;
    {
      KirinoCaptionSnapshot *raw = nullptr;
      CHECK_EQ(kirino_caption_select(c.get(), nullptr, {last, 1000, 0, true}, &raw), KIRINO_OK);
      kirino_caption_snapshot_release(raw);
    }
    CHECK_EQ(kirino_caption_budget_usage(budget).document_bytes, bytes);
    CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, 0x43}), last + 1), KIRINO_LIMIT);
    CHECK_EQ(kirino_caption_advance(c.get(), {last, 1000, 0, true}), KIRINO_OK);
    CHECK_GT(bytes, kirino_caption_budget_usage(budget).document_bytes);
    CHECK_EQ(feed(c.get(), statement({0x0c, 0x0e, 0x43}), last + 1), KIRINO_OK);
  }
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

static auto selected_caption(KirinoCaption *caption, int64_t pts = 1000) {
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(caption, nullptr, {pts, 1000, 0, true}, &raw), KIRINO_OK);
  return std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)>(
      raw, kirino_caption_snapshot_release);
}

static void complete_caption_bodies_ignore_crc_and_bounded_trailing_bytes() {
  for (unsigned variant = 0; variant < 5; ++variant) {
    auto bytes = statement({0x0e, 0x41});
    if (variant == 0)
      bytes.back() ^= 1;
    if (variant == 1)
      bytes.resize(bytes.size() - 2);
    if (variant == 2)
      bytes.push_back(0xff);
    if (variant == 3) {
      Bytes body(bytes.begin() + 8, bytes.end() - 2);
      body.push_back(0xff);
      bytes = group(1, body);
    }
    aribcaption::Context context;
    aribcaption::Decoder direct(context);
    CHECK(direct.Initialize());
    aribcaption::DecodeResult result;
    auto management_data = management();
    direct.Decode(management_data.data(), management_data.size(), 1000, result);
    CHECK_EQ(direct.Decode(bytes.data(), bytes.size(), 1000, result),
             aribcaption::DecodeStatus::kGotCaption);
    CHECK_EQ(result.caption->text, "Ａ");
    auto c = create();
    CHECK_EQ(feed(c.get(), management_data), KIRINO_OK);
    CHECK_EQ(feed(c.get(), bytes), KIRINO_OK);
    auto selected = selected_caption(c.get());
    auto v = kirino_caption_snapshot_view(selected.get());
    CHECK_EQ(std::string(v->text, v->text_size), "Ａ");
    CHECK_EQ(v->time_basis, KIRINO_CAPTION_TIME_PES);
    CHECK_EQ(v->start.value, 1000);
  }
  auto c = create();
  CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
  auto truncated = statement();
  truncated.resize(truncated.size() - 3);
  CHECK_EQ(feed(c.get(), truncated), KIRINO_INVALID_DATA);
  auto whole = statement({0x0e, 0x41});
  Bytes body(whole.begin() + 8, whole.end() - 2);
  const auto split = body.size() / 2;
  auto first = group(1, {body.begin(), body.begin() + split}, 0, 0, 1);
  first.resize(first.size() - 2);
  auto last = group(1, {body.begin() + split, body.end()}, 0, 1, 1);
  last.back() ^= 1;
  CHECK_EQ(feed(c.get(), first), KIRINO_OK);
  CHECK_EQ(feed(c.get(), first), KIRINO_OK);
  CHECK_EQ(feed(c.get(), last), KIRINO_OK);
  const auto selected = selected_caption(c.get());
  CHECK_EQ(std::string(selected->view.text, selected->view.text_size), "Ａ");
}

static void invalid_optional_drcs_cannot_suppress_text_or_leak_partial_definitions() {
  for (bool partial_definition : {false, true}) {
    auto c = create();
    CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
    Bytes drcs{1};
    if (partial_definition) {
      drcs = {2, 0x41, 0x21, 1, 0, 0, 8, 8, 255, 255, 255, 255, 255, 255, 255, 255, 0x41};
    }
    Bytes units{0x1f, 0x30, 0, 0, uint8_t(drcs.size())};
    units.insert(units.end(), drcs.begin(), drcs.end());
    units.insert(units.end(), {0x1f, 0x20, 0, 0, 2, 0x0e, 0x41});
    Bytes body{0, 0, 0, uint8_t(units.size())};
    body.insert(body.end(), units.begin(), units.end());
    CHECK_EQ(feed(c.get(), group(1, body)), KIRINO_OK);
    auto selected = selected_caption(c.get());
    CHECK_EQ(std::string(selected->view.text, selected->view.text_size), "Ａ");
    CHECK(!selected->view.text_complete);
    auto replay = c->stage(c->state, 0);
    CHECK(replay);
    auto glyph = statement({0x1b, 0x28, 0x20, 0x41, 0x21});
    aribcaption::DecodeResult decoded;
    CHECK_EQ(replay->Decode(glyph.data(), glyph.size(), 2000, decoded),
             aribcaption::DecodeStatus::kGotCaption);
    CHECK(decoded.caption->drcs_map.empty());
  }
}

static void bounded_management_units_and_crc_preserve_replay() {
  auto c = create();
  auto original = management();
  Bytes body(original.begin() + 8, original.end() - 2);
  body.resize(body.size() - 3);
  const auto bitmap = bitmap_statement();
  Bytes definitions(bitmap.begin() + 12, bitmap.end() - 2);
  definitions.resize(5 + definitions[4]);
  Bytes units{0x1f, 0x28, 0, 0, 1, 0};
  units.insert(units.end(), definitions.begin(), definitions.end());
  body.insert(body.end(), {0, 0, uint8_t(units.size())});
  body.insert(body.end(), units.begin(), units.end());
  body.push_back(0xff);
  auto data = group(0, body);
  data.resize(data.size() - 2);
  CHECK_EQ(feed(c.get(), data), KIRINO_OK);
  auto replay = c->stage(c->state, 0);
  CHECK(replay);
  auto glyph = statement({0x1b, 0x28, 0x20, 0x41, 0x21});
  aribcaption::DecodeResult decoded;
  CHECK_EQ(replay->Decode(glyph.data(), glyph.size(), 1000, decoded),
           aribcaption::DecodeStatus::kGotCaption);
  CHECK_EQ(decoded.caption->drcs_map.size(), 1u);
}

static void ordinary_caption_timing_errors_fall_back_only_to_valid_pes() {
  for (bool tmd3 : {false, true}) {
    Bytes body{uint8_t(tmd3 ? 0xc0 : 0x40)};
    if (!tmd3)
      body.insert(body.end(), 5, 0xfa);
    body.insert(body.end(), {0, 0, 7, 0x1f, 0x20, 0, 0, 2, 0x0e, 0x41});
    auto data = group(1, body);
    auto c = create();
    CHECK_EQ(feed(c.get(), management()), KIRINO_OK);
    CHECK_EQ(feed(c.get(), data), KIRINO_OK);
    auto selected = selected_caption(c.get());
    CHECK_EQ(std::string(selected->view.text, selected->view.text_size), "Ａ");
    CHECK_EQ(selected->view.time_basis, KIRINO_CAPTION_TIME_PES);
    CHECK_EQ(selected->view.start.value, 1000);
    KirinoPacket packet;
    packet.view.codec = KIRINO_CODEC_ARIB_CAPTION;
    packet.view.payload = data.data();
    packet.view.payload_size = data.size();
    CHECK_EQ(kirino_caption_feed_at(c.get(), &packet, nullptr), KIRINO_INVALID_DATA);
    KirinoCaptionConfig config{};
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
    config.plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE;
    auto superimpose = create(&config);
    data[0] = 0x81;
    packet.view.pts = {1000, 1000, 0, true};
    CHECK_EQ(kirino_caption_feed_at(superimpose.get(), &packet, nullptr), KIRINO_INVALID_DATA);
  }
}

static void malformed_and_fragments() {
  auto c = create();
  display(c.get());
  auto bad = statement();
  bad.resize(bad.size() - 3);
  CHECK_EQ(feed(c.get(), bad), KIRINO_INVALID_DATA);
  bad = statement();
  bad.back() ^= 1;
  CHECK_EQ(feed(c.get(), bad), KIRINO_OK);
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
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.max_input_bytes = 10;
  auto c = create(&config);
  CHECK_EQ(feed(c.get(), management()), KIRINO_LIMIT);
  config = {};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.max_captions = 1;
  c = create(&config);
  display(c.get());
  CHECK_EQ(feed(c.get(), statement(), 2000), KIRINO_LIMIT);
  KirinoCaptionImage *out = nullptr;
  CHECK_EQ(raster_at(c.get(), {1000, 1000, 0, true}, 100000, 100000, &out), KIRINO_LIMIT);
  CHECK(!out);
  config = {};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.max_image_bytes = 4;
  c = create(&config);
  display(c.get());
  CHECK_EQ(raster_at(c.get(), {1000, 1000, 0, true}, 960, 540, &out), KIRINO_LIMIT);
  CHECK(!out);
}

static void clear_releases_history() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.max_captions = 2;
  auto c = create(&config);
  display(c.get());
  CHECK_EQ(feed(c.get(), statement({0x0c}), 2000), KIRINO_OK);
  CHECK_EQ(kirino_caption_image_view(render(c.get(), 2000).get())->region_count, 0);
  CHECK_EQ(kirino_caption_advance(c.get(), {2000, 1000, 0, true}), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement(), 3000), KIRINO_OK);
}

static void partial_context_limit() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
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

static void demux_payload(bool superimpose, bool mobile = false) {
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
                         uint8_t(mobile        ? 0x87
                                 : superimpose ? 0x38
                                               : 0x30),
                         0xfd,
                         3,
                         0,
                         uint8_t(mobile ? 0x12 : 8),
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
                            [](const auto &t) { return t.transport.value.ts.pid == 0x120; });
  CHECK(track != tracks.tracks + tracks.track_count);
  CHECK_EQ(track->caption_plane,
           superimpose ? KIRINO_CAPTION_PLANE_SUPERIMPOSE : KIRINO_CAPTION_PLANE_CAPTION);
  CHECK_EQ(track->caption_format, KIRINO_CAPTION_FORMAT_B24);
  CHECK_EQ(track->caption_profile, mobile ? KIRINO_CAPTION_PROFILE_C : KIRINO_CAPTION_PROFILE_A);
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
    CHECK_EQ(v->track.value, track->id.value);
    CHECK_EQ(v->track.source.value, track->id.source.value);
    CHECK_EQ(v->pts.valid, !superimpose);
    if (!superimpose)
      CHECK_EQ(v->pts.value * 1000 / v->pts.timescale, 1000);
    auto expected = captions ? statement() : management();
    if (superimpose)
      expected[0] = 0x81;
    CHECK_EQ(v->payload_size, expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), v->payload));
    if (!superimpose && !mobile)
      CHECK_EQ(kirino_caption_feed_at(c.get(), p, nullptr), KIRINO_OK);
    ++captions;
  }
  CHECK_EQ(captions, 2);
  if (!superimpose && !mobile)
    CHECK_GT(kirino_caption_image_view(render(c.get()).get())->region_count, 0);
}

static void public_demux_payload() { demux_payload(false); }

static void superimpose_demux_without_pts() { demux_payload(true); }

static void profile_c_track_is_selectable() { demux_payload(false, true); }

static void unknown_profile_is_invalid() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_A;
  config.profile = KIRINO_CAPTION_PROFILE_UNKNOWN;
  KirinoCaption *out = nullptr;
  CHECK_EQ(kirino_caption_create(&config, &out), KIRINO_INVALID_DATA);
  CHECK(!out);
  CHECK_EQ(kirino_caption_create(nullptr, &out), KIRINO_INVALID_DATA);
}

static void profile_c_format_15_decodes_text() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_C;
  auto c = create(&config);
  CHECK_EQ(feed(c.get(), group(0, {0, 1, 0x0a, 'j', 'p', 'n', 0xf0, 0, 0, 0})), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0xb0, 0xa1})), KIRINO_OK);
  auto selected = selected_caption(c.get());
  auto v = kirino_caption_snapshot_view(selected.get());
  CHECK_EQ(v->state, KIRINO_CAPTION_AVAILABLE);
  CHECK_EQ(std::string(v->text, v->text_size), "亜");
  CHECK(v->management_observed);
  CHECK_EQ(v->language_count, 1u);
  CHECK(v->languages[0].supported);
  auto image = render(c.get(), 1000, 640, 360);
  CHECK_GT(kirino_caption_image_view(image.get())->region_count, 0u);
  CHECK(kirino_caption_image_view(image.get())->regions[0].y >= 0);
  CHECK_EQ(feed(c.get(), statement({0x0c}), 2000), KIRINO_OK);
  CHECK_EQ(kirino_caption_snapshot_view(selected_caption(c.get(), 2000).get())->state,
           KIRINO_CAPTION_ABSENT);
}

static void profile_c_pre_management_class_b_preserves_tags() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_C;
  auto c = create(&config);
  for (uint8_t id : {0x21, 0x22})
    CHECK_EQ(feed(c.get(), statement({0xb0, uint8_t(id == 0x21 ? 0xa1 : 0xa2)}, id)), KIRINO_OK);
  for (uint8_t tag : {0, 1}) {
    KirinoCaptionSelection selection{};
    selection.has_language_tag = true;
    selection.language_tag = tag;
    KirinoCaptionSnapshot *raw = nullptr;
    CHECK_EQ(kirino_caption_select(c.get(), &selection, {1000, 1000, 0, true}, &raw), KIRINO_OK);
    auto v = kirino_caption_snapshot_view(raw);
    CHECK_EQ(v->state, KIRINO_CAPTION_AVAILABLE);
    CHECK_EQ(v->language_tag, tag);
    CHECK(!v->management_observed);
    CHECK_EQ(v->language, 0u);
    CHECK_EQ(v->language_count, 0u);
    kirino_caption_snapshot_release(raw);
  }
  CHECK_EQ(feed(c.get(),
                group(0x20, {0, 2, 0x0a, 'j', 'p', 'n', 0xf0, 0x2a, 'j', 'p', 'n', 0xf0, 0, 0, 0})),
           KIRINO_OK);
  auto selected = selected_caption(c.get());
  CHECK_EQ(kirino_caption_snapshot_view(selected.get())->language_count, 2u);
}

static void profile_c_drcs_budget_and_reset() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_C;
  config.max_captions = 1;
  auto c = create(&config);
  CHECK_EQ(feed(c.get(), group(0, {0, 1, 0x0a, 'j', 'p', 'n', 0xf0, 0, 0, 0})), KIRINO_OK);
  CHECK_EQ(feed(c.get(), bitmap_statement()), KIRINO_OK);
  auto selected = selected_caption(c.get());
  CHECK_EQ(kirino_caption_snapshot_view(selected.get())->state, KIRINO_CAPTION_AVAILABLE);
  auto image = render(c.get());
  CHECK_GT(kirino_caption_image_view(image.get())->region_count, 0u);
  CHECK_EQ(feed(c.get(), statement({0xb0, 0xa1}), 2000), KIRINO_LIMIT);
  kirino_caption_reset(c.get(), 1);
  KirinoCaptionSnapshot *raw = nullptr;
  CHECK_EQ(kirino_caption_select(c.get(), nullptr, {1000, 1000, 1, true}, &raw), KIRINO_OK);
  CHECK_EQ(kirino_caption_snapshot_view(raw)->state, KIRINO_CAPTION_UNOBSERVED);
  kirino_caption_snapshot_release(raw);
  CHECK_EQ(kirino_caption_snapshot_view(selected.get())->state, KIRINO_CAPTION_AVAILABLE);
}

static void profile_c_statements_reset_position_color_and_drcs() {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B24;
  config.profile = KIRINO_CAPTION_PROFILE_C;
  auto c = create(&config), fresh = create(&config);
  auto m = group(0, {0, 1, 0x0a, 'j', 'p', 'n', 0xf0, 0, 0, 0});
  CHECK_EQ(feed(c.get(), m), KIRINO_OK);
  CHECK_EQ(feed(fresh.get(), m), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x81, 0xb0, 0xa1})), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0xb0, 0xa1}), 2000), KIRINO_OK);
  CHECK_EQ(feed(fresh.get(), statement({0xb0, 0xa1}), 2000), KIRINO_OK);
  CHECK(image_bytes(render(c.get(), 2000).get()) == image_bytes(render(fresh.get(), 2000).get()));
  CHECK_EQ(feed(c.get(), bitmap_statement(), 3000), KIRINO_OK);
  CHECK_EQ(feed(c.get(), statement({0x21}), 4000), KIRINO_OK);
  CHECK_EQ(feed(fresh.get(), statement({0x21}), 4000), KIRINO_OK);
  CHECK(image_bytes(render(c.get(), 4000).get()) == image_bytes(render(fresh.get(), 4000).get()));
}

static void caption_formats_are_profile_scoped() {
  for (auto profile : {KIRINO_CAPTION_PROFILE_A, KIRINO_CAPTION_PROFILE_C}) {
    for (uint8_t format : {0x80, 0xf0, 0xf4, 0xf1}) {
      KirinoCaptionConfig config{};
      config.format = KIRINO_CAPTION_FORMAT_B24;
      config.profile = profile;
      auto c = create(&config);
      CHECK_EQ(feed(c.get(), group(0, {0, 1, 0x0a, 'j', 'p', 'n', format, 0, 0, 0})), KIRINO_OK);
      auto selected = selected_caption(c.get());
      auto v = kirino_caption_snapshot_view(selected.get());
      CHECK_EQ(v->language_count, 1u);
      CHECK_EQ(v->languages[0].supported,
               profile == KIRINO_CAPTION_PROFILE_C ? format == 0xf0 : format == 0x80);
    }
  }
}

// Synthetic ARIB STD-B62 access units: one TTML document plus same-unit
// subsample resources, carried as an MMT sample like the demuxer emits.
namespace b62 {
struct Resource {
  uint8_t subsample, data_type;
  Bytes bytes;
};

struct Unit {
  kirino::mmt::Budget budget;
  std::shared_ptr<const kirino::mmt::TrackConfiguration> configuration;
  std::shared_ptr<const kirino::mmt::Sample> sample;
  KirinoPacket packet;
};

// ARIB STD-B60 subtitle OPM/TMD of the unit. TMD 8 places TTML times from
// the MPU presentation time, here the packet PTS.
struct Timing {
  uint8_t operation_mode = 1, timing_mode = 8;
  std::optional<int64_t> reference_start;
  bool has_pts = true, has_subtitle = true;
  uint8_t tag = 0;
  std::optional<uint32_t> mpu;
};

std::unique_ptr<Unit> unit(const std::string &ttml, std::vector<Resource> resources = {},
                           int64_t pts = 0, Timing timing = {}) {
  auto u = std::make_unique<Unit>();
  kirino::mmt::TrackConfiguration::View view{};
  auto &d = view.description;
  d.track = {{20}, 42};
  d.service = {{20}, 7};
  d.observation = {{20}, 3};
  d.revision = 1;
  d.codec = KIRINO_CODEC_B62;
  d.kind = KIRINO_MEDIA_CAPTION;
  d.framing = KIRINO_PAYLOAD_B62_NATIVE;
  d.caption_format = KIRINO_CAPTION_FORMAT_B62;
  d.time_base_num = 1;
  d.time_base_den = 1000;
  kirino::mmt::SubtitleConfiguration subtitle{};
  subtitle.operation_mode = timing.operation_mode;
  subtitle.timing_mode = timing.timing_mode;
  subtitle.tag = timing.tag;
  if (timing.has_subtitle)
    d.subtitle = subtitle;
  view.context = kirino::mmt::HcfbContext{1};
  const std::array<uint8_t, 2> package{0, 3}, asset{0, 4};
  view.package = package;
  view.asset = asset;
  CHECK_EQ(kirino::mmt::TrackConfiguration::copy(view, u->budget, u->configuration), KIRINO_OK);
  kirino::mmt::Sample::Header header{};
  header.observation = d.observation;
  header.track = d.track;
  header.configuration_revision = 1;
  header.epoch = 3;
  header.pts = {pts, 1000, 3, timing.has_pts};
  header.mpu_sequence_number = timing.mpu;
  if (timing.has_subtitle)
    header.subtitle_timing_mode = timing.timing_mode;
  if (timing.reference_start)
    header.subtitle_reference_start_pts = KirinoTime{*timing.reference_start, 1000, 3, true};
  std::vector<kirino::mmt::Sample::ResourceView> views;
  for (const auto &r : resources)
    views.push_back({r.subsample, r.data_type, r.bytes});
  const Bytes payload(ttml.begin(), ttml.end());
  CHECK_EQ(
      kirino::mmt::Sample::copy(header, u->configuration, {payload, views}, u->budget, u->sample),
      KIRINO_OK);
  auto &p = u->packet.view;
  p.codec = KIRINO_CODEC_B62;
  p.epoch = 0;
  p.pts = {pts, 1000, 0, timing.has_pts};
  p.payload = u->sample->payload.data();
  p.payload_size = u->sample->payload.size();
  u->packet.mmt_sample = u->sample;
  return u;
}

Caption store(KirinoCaptionBudget *budget = nullptr) {
  KirinoCaptionConfig config{};
  config.format = KIRINO_CAPTION_FORMAT_B62;
  config.plane = KIRINO_CAPTION_PLANE_CAPTION;
  config.budget = budget;
  return create(&config);
}

using Snapshot = std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)>;

Snapshot select(KirinoCaption *c, int64_t at) {
  KirinoCaptionSnapshot *s = nullptr;
  CHECK_EQ(kirino_caption_select(c, nullptr, {at, 1000, 0, true}, &s), KIRINO_OK);
  return {s, kirino_caption_snapshot_release};
}

KirinoCaptionState state(KirinoCaption *c, int64_t at) {
  return kirino_caption_snapshot_view(select(c, at).get())->state;
}

KirinoStatus render(KirinoCaptionSnapshot *s, int w, int h, Image &out) {
  KirinoCaptionRenderer *r = nullptr;
  CHECK_EQ(kirino_caption_renderer_create(nullptr, &r), KIRINO_OK);
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> owned(
      r, kirino_caption_renderer_destroy);
  KirinoCaptionRenderRequest request{};
  request.width = w;
  request.height = h;
  KirinoCaptionImage *image = nullptr;
  auto status = kirino_caption_snapshot_render(r, s, &request, &image);
  out.reset(image);
  return status;
}

// 1x1 opaque blue PNG.
const Bytes blue_png{0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
                     0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
                     0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
                     0x0d, 0x49, 0x44, 0x41, 0x54, 0x08, 0xd7, 0x63, 0x60, 0x60, 0xf8, 0xff,
                     0x1f, 0x00, 0x03, 0x02, 0x01, 0xff, 0x1d, 0x72, 0x64, 0xd4, 0x00, 0x00,
                     0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
const std::string head =
    R"(<tt xmlns="http://www.w3.org/ns/ttml" xmlns:tts="http://www.w3.org/ns/ttml#styling"
 xmlns:ttp="http://www.w3.org/ns/ttml#parameter" xmlns:arib-tt="http://www.arib.or.jp/ns/arib-tt"
 xmlns:smpte="http://www.smpte-ra.org/schemas/2052-1/2013/smpte-tt" xml:lang="ja" )";
} // namespace b62

// Ruby text renders with the document's sidecar, which every cue of the
// document shares and the budget charges once.
static void b62_ruby_sidecar_is_shared_and_charged_once() {
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(nullptr, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owned(
      budget, kirino_caption_budget_release);
  auto c = b62::store(budget);
  const auto base = kirino_caption_budget_usage(budget).document_bytes;
  auto u = b62::unit(b62::head + R"(ttp:extent="1920px 1080px">
 <head><layout><region xml:id="r" tts:origin="100px 700px" tts:extent="1700px 300px"/></layout></head>
 <body><div>
  <p region="r" begin="0s" end="2s"><span xml:id="base">本文</span><span arib-tt:ruby="base">ほんぶん</span></p>
  <p region="r" begin="2s" end="4s">次の字幕</p>
 </div></body></tt>)");
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  const auto &items = c->timeline[0];
  CHECK_GT(items.size(), 1u);
  const auto sidecar = items.front()->b62;
  CHECK(sidecar && sidecar->value);
  size_t cues = 0;
  for (const auto &doc : items) {
    CHECK(doc->b62 == sidecar);
    cues += doc->reservation->documents;
  }
  CHECK_EQ(kirino_caption_budget_usage(budget).document_bytes - base,
           cues + sidecar->reservation->documents);
  CHECK_EQ(c->retained, cues + sidecar->reservation->documents);
  const auto &ruby = sidecar->value->ruby_associations();
  CHECK_EQ(ruby.size(), 1u);
  CHECK(ruby[0].annotation_text == "ほんぶん");
  CHECK(ruby[0].target_text == "本文");
  {
    auto s = b62::select(c.get(), 500);
    const auto &v = *kirino_caption_snapshot_view(s.get());
    CHECK_EQ(v.state, KIRINO_CAPTION_AVAILABLE);
    CHECK(std::string(v.text, v.text_size).find("本文") != std::string::npos);
    CHECK(v.text_complete);
    CHECK(s->document->b62 == sidecar);
    const auto &regions = s->document->caption->regions;
    CHECK(std::any_of(regions.begin(), regions.end(), [](auto &r) { return r.is_ruby; }));
    Image image(nullptr, kirino_caption_image_release);
    CHECK_EQ(b62::render(s.get(), 1920, 1080, image), KIRINO_OK);
    CHECK_GT(kirino_caption_image_view(image.get())->region_count, 0u);
    // The re-sent document publishes nothing new and adds no sidecar charge.
    const auto revision = c->content_revision;
    const auto retained = c->retained;
    CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
    CHECK_EQ(c->content_revision, revision);
    CHECK_EQ(c->retained, retained);
    // Advancing past every shared cue but the last keeps the sidecar charged.
    const auto before = items.size();
    CHECK_EQ(kirino_caption_advance(c.get(), {2000, 1000, 0, true}), KIRINO_OK);
    CHECK_GT(before, items.size());
    size_t remaining = 0;
    for (const auto &doc : items)
      remaining += doc->reservation->documents;
    CHECK_EQ(c->retained, remaining + sidecar->reservation->documents);
  }
  kirino_caption_reset(c.get(), 0);
  CHECK_EQ(c->retained, 0u);
  CHECK(sidecar.use_count() == 1);
  // The test's own reference keeps the one charge until released.
  CHECK_EQ(kirino_caption_budget_usage(budget).document_bytes - base,
           sidecar->reservation->documents);
}

// Background images are cues of their own: an image-only cue is available
// with empty, incomplete text, and renders its PNG/SVG resource in place.
static void b62_background_image_only_cues_render() {
  const std::string svg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="30" height="20"><rect width="30" height="20" fill="#00ff00"/></svg>)";
  auto u = b62::unit(b62::head + R"(ttp:extent="100px 100px">
 <head><layout><region xml:id="png" tts:origin="10px 20px" tts:extent="20px 10px"/>
  <region xml:id="svg" tts:origin="40px 50px" tts:extent="30px 20px"/></layout></head>
 <body><div><div region="png" begin="0s" end="1s" smpte:backgroundImage="subt://1"/>
  <div region="svg" begin="1s" end="2s" smpte:backgroundImage="subt://2"/></div></body></tt>)",
                     {{1, 1, b62::blue_png}, {2, 2, Bytes(svg.begin(), svg.end())}});
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);

  struct Expect {
    int64_t at;
    int x, y, w, h;
    uint8_t r, g, b;
  };

  for (const auto &e :
       {Expect{0, 10, 20, 20, 10, 0, 0, 255}, Expect{1500, 40, 50, 30, 20, 0, 255, 0}}) {
    auto s = b62::select(c.get(), e.at);
    const auto &v = *kirino_caption_snapshot_view(s.get());
    CHECK_EQ(v.state, KIRINO_CAPTION_AVAILABLE);
    CHECK_EQ(v.text_size, 0u);
    CHECK(!v.text_complete);
    Image image(nullptr, kirino_caption_image_release);
    CHECK_EQ(b62::render(s.get(), 100, 100, image), KIRINO_OK);
    const auto &iv = *kirino_caption_image_view(image.get());
    CHECK_EQ(iv.region_count, 1u);
    const auto &region = iv.regions[0];
    CHECK_EQ(region.x, e.x);
    CHECK_EQ(region.y, e.y);
    CHECK_EQ(region.width, e.w);
    CHECK_EQ(region.height, e.h);
    CHECK_EQ(region.rgba[0], e.r);
    CHECK(region.rgba[1] >= (e.g ? 254 : 0));
    CHECK_EQ(region.rgba[2], e.b);
    CHECK_EQ(region.rgba[3], 255);
  }
  CHECK_EQ(b62::state(c.get(), 2500), KIRINO_CAPTION_ABSENT);
  // A PNG whose declared size exceeds the image budget is refused before decode.
  Bytes huge = b62::blue_png;
  huge[16] = huge[20] = 0;
  huge[17] = huge[21] = 0;
  huge[18] = huge[22] = 0x40;
  huge[19] = huge[23] = 0;
  auto large = b62::unit(b62::head + R"(ttp:extent="100px 100px">
 <head><layout><region xml:id="png" tts:origin="10px 20px" tts:extent="20px 10px"/></layout></head>
 <body><div region="png" begin="0s" end="1s" smpte:backgroundImage="subt://1"/></body></tt>)",
                         {{1, 1, huge}});
  auto limited = b62::store();
  CHECK_EQ(kirino_caption_feed_at(limited.get(), &large->packet, nullptr), KIRINO_OK);
  auto s = b62::select(limited.get(), 0);
  CHECK_EQ(kirino_caption_snapshot_view(s.get())->state, KIRINO_CAPTION_AVAILABLE);
  Image image(nullptr, kirino_caption_image_release);
  CHECK_EQ(b62::render(s.get(), 100, 100, image), KIRINO_LIMIT);
}

// Only same-unit subt:// resources resolve. Network, file, cross-unit and
// entity references are never fetched, so such a cue shows nothing.
static void b62_external_references_are_refused() {
  auto u = b62::unit(b62::head + R"(ttp:extent="100px 100px">
 <head><layout><region xml:id="box" tts:origin="10px 20px" tts:extent="20px 10px"/></layout></head>
 <body><div>
  <div region="box" begin="0s" end="1s" smpte:backgroundImage="http://example.invalid/a.png"/>
  <div region="box" begin="1s" end="2s" smpte:backgroundImage="file:///etc/hosts"/>
  <div region="box" begin="2s" end="3s" smpte:backgroundImage="subt://9"/>
  <div region="box" begin="3s" end="4s" smpte:backgroundImage="subt://1"/>
 </div></body></tt>)",
                     {{1, 6, Bytes{'<', 's', 'v', 'g', '/', '>'}}});
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  CHECK(!c->timeline[0].empty());
  CHECK_EQ(c->timeline[0].front()->b62->value->background_images().size(), 4u);
  for (const auto &doc : c->timeline[0]) {
    CHECK(doc->b62);
    for (const auto &image : doc->b62->value->background_images())
      CHECK(!image.source.resolved ||
            image.source.resolved->kind == aribcaption::B62ResourceKind::kUnknown);
  }
  for (int64_t at : {500, 1500, 2500, 3500})
    CHECK_EQ(b62::state(c.get(), at), KIRINO_CAPTION_ABSENT);
  // An external entity is not expanded into caption text.
  auto entity =
      b62::unit(R"(<?xml version="1.0"?><!DOCTYPE tt [<!ENTITY x SYSTEM "file:///etc/hosts">]>)" +
                b62::head + R"(><body><div><p begin="0s" end="1s">a&x;b</p></div></body></tt>)");
  auto e = b62::store();
  const auto status = kirino_caption_feed_at(e.get(), &entity->packet, nullptr);
  std::cerr << "B62 external entity document status=" << int(status)
            << " cues=" << e->timeline[0].size() << '\n';
  CHECK(status == KIRINO_OK || status == KIRINO_INVALID_DATA);
  for (const auto &doc : e->timeline[0])
    CHECK(doc->caption->text.find("localhost") == std::string::npos);
}

// The subtitle configuration's OPM and TMD place a document's TTML times; an
// unsupported or reserved mode, or a missing time origin, refuses the document
// instead of placing it at a guessed time.
static void b62_timing_modes_place_or_refuse_documents() {
  const auto ttml = b62::head + R"(ttp:extent="1920px 1080px">
 <body><div><p begin="1s" end="2s">字幕</p></div></body></tt>)";

  struct Case {
    const char *name;
    b62::Timing timing;
    KirinoStatus status;
    int64_t start;
  };

  // The document arrives at 10 s; with a 9.5 s reference start its cue at
  // TTML 1 s lies after the document, as the decoder drops elapsed scenes.
  const Case cases[] = {
      {"reference start", {1, 2, 9500}, KIRINO_OK, 10500},
      {"live reference start", {0, 2, 9500}, KIRINO_OK, 10500},
      {"program reference start", {2, 2, 9500}, KIRINO_OK, 10500},
      {"MPU timestamp", {1, 8}, KIRINO_OK, 11000},
      {"no timing", {1, 15}, KIRINO_OK, 10000},
      {"reference start missing", {1, 2}, KIRINO_INVALID_DATA, 0},
      {"UTC", {1, 0, 9500}, KIRINO_UNSUPPORTED, 0},
      {"reserved TMD", {1, 1, 9500}, KIRINO_UNSUPPORTED, 0},
      {"reserved OPM", {3, 2, 9500}, KIRINO_UNSUPPORTED, 0},
      {"no subtitle configuration", {1, 8, {}, true, false}, KIRINO_UNSUPPORTED, 0},
      {"no document PTS", {1, 8, {}, false}, KIRINO_INVALID_DATA, 0},
  };
  for (const auto &c : cases) {
    std::cerr << "B62 timing " << c.name << '\n';
    auto u = b62::unit(ttml, {}, 10000, c.timing);
    auto store = b62::store();
    CHECK_EQ(kirino_caption_feed_at(store.get(), &u->packet, nullptr), c.status);
    const auto &items = store->timeline[0];
    if (c.status != KIRINO_OK) {
      CHECK(items.empty());
      CHECK_EQ(b62::state(store.get(), 11500), KIRINO_CAPTION_PENDING);
      continue;
    }
    CHECK(!items.empty());
    CHECK_EQ(items.front()->caption->pts, c.start);
    auto s = b62::select(store.get(), c.start + 500);
    const auto &v = *kirino_caption_snapshot_view(s.get());
    CHECK_EQ(v.state, KIRINO_CAPTION_AVAILABLE);
    CHECK(std::string(v.text, v.text_size) == "字幕");
    // Without document timing a cue lasts until another document replaces it.
    CHECK_EQ(v.end.valid, c.timing.timing_mode != 15);
    CHECK_EQ(b62::state(store.get(), c.start - 1), KIRINO_CAPTION_ABSENT);
  }
}

// A B24 management language tag names nothing in a B62 store, whose one
// timeline serves every selection.
static void b62_selection_ignores_b24_language_tag() {
  auto u = b62::unit(b62::head + R"(ttp:extent="1920px 1080px">
 <body><div><p begin="0s" end="2s">字幕</p></div></body></tt>)");
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  for (uint8_t tag : {0, 1, 3, 7}) {
    KirinoCaptionSelection selection{};
    selection.has_language_tag = true;
    selection.language_tag = tag;
    KirinoCaptionSnapshot *raw = nullptr;
    CHECK_EQ(kirino_caption_select(c.get(), &selection, {500, 1000, 0, true}, &raw), KIRINO_OK);
    b62::Snapshot s(raw, kirino_caption_snapshot_release);
    const auto &v = *kirino_caption_snapshot_view(s.get());
    CHECK_EQ(v.state, KIRINO_CAPTION_AVAILABLE);
    CHECK_EQ(v.language_tag, 0);
    CHECK(std::string(v.text, v.text_size) == "字幕");
  }
}

// The asset's subtitle_tag is reported, and the selection's tag is not a filter.
static void b62_snapshot_reports_the_subtitle_tag() {
  b62::Timing timing;
  timing.tag = 3;
  auto u = b62::unit(b62::head + R"(ttp:extent="1920px 1080px">
 <body><div><p begin="0s" end="2s">字幕</p></div></body></tt>)",
                     {}, 0, timing);
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  KirinoCaptionSnapshot *raw = nullptr;
  KirinoCaptionSelection selection{};
  CHECK_EQ(kirino_caption_select(c.get(), &selection, {500, 1000, 0, true}, &raw), KIRINO_OK);
  b62::Snapshot s(raw, kirino_caption_snapshot_release);
  CHECK_EQ(kirino_caption_snapshot_view(s.get())->language_tag, 3);
}

// A resource sent earlier in the MPU resolves for a later unit of that MPU,
// and stays out of reach of the next MPU.
static void b62_resources_scope_to_their_mpu() {
  const auto cue = b62::head + R"(ttp:extent="100px 100px">
 <head><layout><region xml:id="box" tts:origin="10px 20px" tts:extent="20px 10px"/></layout></head>
 <body><div region="box" begin="0s" end="1s" smpte:backgroundImage="subt://1"/></body></tt>)";
  auto resolved = [&](int64_t pts, uint32_t mpu, std::vector<b62::Resource> resources, Caption &c) {
    b62::Timing timing;
    timing.mpu = mpu;
    auto u = b62::unit(cue, std::move(resources), pts, timing);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
    return b62::state(c.get(), pts + 500) == KIRINO_CAPTION_AVAILABLE;
  };
  auto c = b62::store();
  CHECK(resolved(0, 5, {{1, 1, b62::blue_png}}, c));
  CHECK(resolved(2000, 5, {}, c));
  CHECK(!resolved(4000, 6, {}, c));
}

namespace b62 {
uint32_t crc32(const uint8_t *data, size_t size) {
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int k = 0; k < 8; ++k)
      crc = crc & 1 ? 0xedb88320u ^ (crc >> 1) : crc >> 1;
  }
  return ~crc;
}

// blue_png with a private ancillary chunk of the given size after IHDR.
Bytes padded_png(size_t padding) {
  Bytes chunk{uint8_t(padding >> 24),
              uint8_t(padding >> 16),
              uint8_t(padding >> 8),
              uint8_t(padding),
              'p',
              'r',
              'V',
              't'};
  chunk.resize(chunk.size() + padding, 0x5a);
  const auto crc = crc32(chunk.data() + 4, chunk.size() - 4);
  for (int shift : {24, 16, 8, 0})
    chunk.push_back(uint8_t(crc >> shift));
  Bytes png(blue_png.begin(), blue_png.begin() + 33);
  png.insert(png.end(), chunk.begin(), chunk.end());
  png.insert(png.end(), blue_png.begin() + 33, blue_png.end());
  return png;
}
} // namespace b62

// Rendering charges only the cue copy and transient decode workspace: the
// shared sidecar is already held once by the store, so a sidecar near the
// budget does not keep its own cues from rendering.
static void b62_large_sidecar_renders_within_budget() {
  KirinoCaptionBudget *budget = nullptr;
  CHECK_EQ(kirino_caption_budget_create(nullptr, &budget), KIRINO_OK);
  std::unique_ptr<KirinoCaptionBudget, decltype(&kirino_caption_budget_release)> owned(
      budget, kirino_caption_budget_release);
  auto u = b62::unit(b62::head + R"(ttp:extent="1920px 1080px">
 <head><layout><region xml:id="box" tts:origin="10px 20px" tts:extent="20px 10px"/></layout></head>
 <body><div><p begin="0s" end="2s">字幕</p>
  <div region="box" begin="5s" end="6s" smpte:backgroundImage="subt://1"/></div></body></tt>)",
                     {{1, 1, b62::padded_png(2 * 1024 * 1024)}});
  auto c = b62::store(budget);
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  const auto sidecar = c->timeline[0].front()->b62;
  CHECK(sidecar);
  const auto sidecar_bytes = sidecar->reservation->documents;
  CHECK_GT(sidecar_bytes, 2u * 1024 * 1024);
  // Leave less headroom than the sidecar itself.
  budget->limits.max_document_bytes =
      kirino_caption_budget_usage(budget).document_bytes + sidecar_bytes / 2;
  auto s = b62::select(c.get(), 500);
  CHECK_EQ(kirino_caption_snapshot_view(s.get())->state, KIRINO_CAPTION_AVAILABLE);
  Image image(nullptr, kirino_caption_image_release);
  CHECK_EQ(b62::render(s.get(), 1920, 1080, image), KIRINO_OK);
  CHECK_GT(kirino_caption_image_view(image.get())->region_count, 0u);
}

// The caption store and the renderer bound region images alike. Text at the bottom
// of a full-plane region needs all of it, about 127 MiB at 7680 x 4320.
static void b62_full_plane_region_renders_at_8k() {
  auto u = b62::unit(b62::head + R"(ttp:extent="3840px 2160px">
 <head><layout><region xml:id="r" tts:origin="0px 0px" tts:extent="3840px 2160px"
   tts:displayAlign="after" tts:textAlign="end"/></layout></head>
 <body><div><p region="r" begin="0s" end="2s">字幕</p></div></body></tt>)");
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  auto s = b62::select(c.get(), 500);
  Image image(nullptr, kirino_caption_image_release);
  CHECK_EQ(b62::render(s.get(), 7680, 4320, image), KIRINO_OK);
  const auto &v = *kirino_caption_image_view(image.get());
  CHECK_EQ(v.region_count, 1u);
  CHECK_GT(v.regions[0].size, 64u * 1024 * 1024);
}

// BS8K lays out every line in its own 2480 x 1928 region of the 3840 x 2160
// plane, whatever the text needs. Only the part that holds the text is drawn.
static void b62_broadcast_regions_fit_their_text() {
  auto u = b62::unit(b62::head + R"(ttp:extent="3840px 2160px">
 <head><layout><region xml:id="a" tts:origin="680px 1076px" tts:extent="2480px 1928px"/>
  <region xml:id="b" tts:origin="680px 1316px" tts:extent="2480px 1928px"/>
  <region xml:id="c" tts:origin="680px 1556px" tts:extent="2480px 1928px"/>
  <region xml:id="d" tts:origin="680px 1796px" tts:extent="2480px 1928px"/></layout></head>
 <body><div tts:fontSize="144px"><p region="a" begin="0s" end="2s">一行目</p>
  <p region="b" begin="0s" end="2s">二行目</p><p region="c" begin="0s" end="2s">三行目</p>
  <p region="d" begin="0s" end="2s">四行目</p></div></body></tt>)");
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
  auto s = b62::select(c.get(), 500);
  CHECK_EQ(kirino_caption_snapshot_view(s.get())->state, KIRINO_CAPTION_AVAILABLE);
  Image image(nullptr, kirino_caption_image_release);
  CHECK_EQ(b62::render(s.get(), 7680, 4320, image), KIRINO_OK);
  const auto &v = *kirino_caption_image_view(image.get());
  CHECK_EQ(v.region_count, 4u);
  for (size_t n = 0; n < v.region_count; ++n) {
    const auto &r = v.regions[n];
    CHECK_EQ(r.x, 1360);
    CHECK_EQ(r.y, int(2152 + 480 * n));
    CHECK(r.height < 3856 / 4);
    CHECK(std::any_of(r.rgba, r.rgba + r.size, [](auto value) { return value != 0; }));
  }
}

namespace {
// One frame of premultiplied RGBA. Region images are copied in order, so a pixel
// that a region image no longer covers has to have been transparent.
struct Frame {
  int width, height;
  std::vector<uint8_t> rgba = std::vector<uint8_t>(size_t(width) * size_t(height) * 4);

  void draw(int x, int y, int w, int h, size_t stride, const uint8_t *source) {
    for (int row = std::max(0, -y); row < h && y + row < height; ++row)
      for (int column = std::max(0, -x); column < w && x + column < width; ++column) {
        const auto *pixel = source + size_t(row) * stride + size_t(column) * 4;
        if (pixel[3])
          std::copy_n(pixel, 4, &rgba[(size_t(y + row) * size_t(width) + size_t(x + column)) * 4]);
      }
  }
};

// Compares the caption with the dependency's own output for the regions as broadcast.
void check_matches_declared_regions(KirinoCaptionSnapshot *s, int w, int h) {
  const auto &document = *s->document;
  aribcaption::Context context;
  aribcaption::Renderer renderer(context);
  CHECK(renderer.Initialize(aribcaption::CaptionType::kCaption));
  CHECK(renderer.SetFrameSize(w, h));
  CHECK(renderer.SetMargins(0, 0, 0, 0));
  if (document.b62) {
    aribcaption::B62DocumentDecodeResult submission;
    submission.captions.push_back(*document.caption);
    submission.sidecar = document.b62->value;
    CHECK(renderer.AppendB62Document(std::move(submission)));
  } else {
    CHECK(renderer.AppendCaption(*document.caption));
  }
  aribcaption::RenderResult declared;
  CHECK(renderer.Render(document.caption->pts, declared) == aribcaption::RenderStatus::kGotImage);
  Frame expected{w, h}, actual{w, h};
  for (const auto &i : declared.images)
    expected.draw(i.dst_x, i.dst_y, i.width, i.height, size_t(i.stride), i.bitmap.data());
  CHECK(std::any_of(expected.rgba.begin(), expected.rgba.end(), [](auto v) { return v != 0; }));

  Image image(nullptr, kirino_caption_image_release);
  CHECK_EQ(b62::render(s, w, h, image), KIRINO_OK);
  const auto &v = *kirino_caption_image_view(image.get());
  for (size_t n = 0; n < v.region_count; ++n) {
    const auto &r = v.regions[n];
    actual.draw(r.x, r.y, r.width, r.height, r.stride, r.rgba);
  }
  // CoreGraphics places outlines from the bottom of the image, so their
  // antialiasing may round differently by one step when its height changes.
  CHECK(std::equal(actual.rgba.begin(), actual.rgba.end(), expected.rgba.begin(),
                   [](int a, int b) { return std::abs(a - b) <= 1; }));
}
} // namespace

// Fitting a region to its text cuts nothing off, including outlines, descenders
// and sizes that are not a whole multiple of the plane.
static void fitted_regions_keep_the_whole_text() {
  const std::pair<int, int> sizes[] = {{3840, 2160}, {1920, 1080}, {1366, 768}};
  for (const char *body : {
           R"(<p region="r" begin="0s" end="2s">gjpqyÅ字幕</p>)",
           R"(<p region="r" begin="0s" end="2s" tts:textOutline="#000000ff 12px">gjpqyÅ字幕</p>)",
           R"(<p region="r" begin="0s" end="2s" tts:lineHeight="144px"
               tts:textOutline="#000000ff 12px">██</p>)",
           R"(<p region="r" begin="0s" end="2s" tts:textDecoration="underline">gjpqy字幕</p>)",
           R"(<p region="r" begin="0s" end="2s" tts:lineHeight="100px">gjpqy<br/>字幕gjpqy</p>)",
           R"(<p region="r" begin="0s" end="2s"><span tts:backgroundColor="#0000ff80"
               tts:border="8px solid #ff0000ff">gjpqy字幕</span></p>)",
           R"(<p region="r" begin="0s" end="2s"><span xml:id="base">本文</span><span
               arib-tt:ruby="base">ほんぶん</span></p>)",
           R"(<p region="v" begin="0s" end="2s">縦書きの字幕</p>)",
       }) {
    auto u = b62::unit(b62::head + R"(ttp:extent="3840px 2160px">
 <head><layout><region xml:id="r" tts:origin="681px 1157px" tts:extent="2480px 1928px"
    tts:textAlign="start"/>
  <region xml:id="v" tts:origin="3161px 157px" tts:extent="2480px 1928px"
    tts:writingMode="tbrl"/></layout></head>
 <body><div tts:fontSize="144px">)" +
                       body + "</div></body></tt>");
    auto c = b62::store();
    CHECK_EQ(kirino_caption_feed_at(c.get(), &u->packet, nullptr), KIRINO_OK);
    auto s = b62::select(c.get(), 500);
    CHECK_EQ(kirino_caption_snapshot_view(s.get())->state, KIRINO_CAPTION_AVAILABLE);
    for (auto [w, h] : sizes)
      check_matches_declared_regions(s.get(), w, h);
  }
  auto c = create();
  display(c.get());
  auto s = b62::select(c.get(), 1000);
  CHECK_EQ(kirino_caption_snapshot_view(s.get())->state, KIRINO_CAPTION_AVAILABLE);
  for (auto [w, h] : sizes)
    check_matches_declared_regions(s.get(), w, h);
}

// A re-sent document neither restores cues that advance reclaimed nor
// changes the content revision; a cue that differs only in geometry or
// sidecar is new content and is selected over the one at its start.
static void b62_duplicates_compare_geometry_sidecar_and_history() {
  auto document = [](const std::string &origin, const std::string &extra = {}) {
    return b62::head + R"(ttp:extent="1920px 1080px">
 <head><layout><region xml:id="r" tts:origin=")" +
           origin +
           R"(" tts:extent="1700px 300px"/></layout></head>
 <body><div>
  <p region="r" begin="0s" end="2s"><span xml:id="base">本文</span><span arib-tt:ruby="base">ほんぶん</span></p>
  <p region="r" begin="2s" end="4s">次の字幕</p>)" +
           extra + R"(
 </div></body></tt>)";
  };
  auto first = b62::unit(document("100px 700px"));
  auto c = b62::store();
  CHECK_EQ(kirino_caption_feed_at(c.get(), &first->packet, nullptr), KIRINO_OK);
  const auto &items = c->timeline[0];
  const auto count = items.size();
  CHECK_GT(count, 1u);
  CHECK_EQ(kirino_caption_advance(c.get(), {2500, 1000, 0, true}), KIRINO_OK);
  const auto kept = items.size();
  CHECK_GT(count, kept);
  const auto revision = c->content_revision;
  const auto retained = c->retained;
  CHECK_EQ(kirino_caption_feed_at(c.get(), &first->packet, nullptr), KIRINO_OK);
  CHECK_EQ(items.size(), kept);
  CHECK_EQ(c->content_revision, revision);
  CHECK_EQ(c->retained, retained);
  // The same cues moved elsewhere, or sharing a sidecar with another
  // background, are a new document.
  const std::string background =
      R"(<div region="r" begin="5s" end="6s" smpte:backgroundImage="subt://1"/>)";
  for (const auto &[origin, extra] :
       {std::pair<std::string, std::string>{"100px 500px", ""},
        std::pair<std::string, std::string>{"100px 700px", background}}) {
    auto changed = b62::unit(document(origin, extra), {{1, 1, b62::blue_png}});
    auto fresh = b62::store();
    CHECK_EQ(kirino_caption_feed_at(fresh.get(), &first->packet, nullptr), KIRINO_OK);
    const auto before = fresh->timeline[0].size();
    const auto newest = fresh->serial;
    const auto at = fresh->content_revision;
    CHECK_EQ(kirino_caption_feed_at(fresh.get(), &changed->packet, nullptr), KIRINO_OK);
    // In segment operation the changed document replaces the earlier one.
    CHECK_GT(before, 0u);
    for (const auto &doc : fresh->timeline[0])
      CHECK_GT(doc->serial, newest);
    CHECK_GT(fresh->content_revision, at);
    auto s = b62::select(fresh.get(), 500);
    CHECK_GT(s->document->serial, newest);
  }
}

// A superimposition in live or segment operation shows each document until
// the next one, and the broadcaster ends it with a document whose body holds
// no content. The recorded BS4K superimposition uses segment operation
// without timing control (ARIB STD-B60 OPM 1, TMD 15).
static void b62_live_empty_document_clears() {
  for (auto [operation, mode] : {std::pair<uint8_t, uint8_t>{0, 8}, {0, 15}, {1, 15}}) {
    auto c = b62::store();
    b62::Timing live{};
    live.operation_mode = operation;
    live.timing_mode = mode;
    auto shown = b62::unit(b62::head + R"(ttp:extent="1920px 1080px"><head><layout>
 <region xml:id="r" tts:origin="0px 0px" tts:extent="1920px 1080px"/></layout></head>
 <body><div><p region="r"><span>震度３</span></p></div></body></tt>)",
                           {}, 1000, live);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &shown->packet, nullptr), KIRINO_OK);
    CHECK_GT(kirino_caption_snapshot_view(b62::select(c.get(), 3000).get())->text_size, 0u);
    auto cleared = b62::unit(b62::head + R"(><head/><body><div><p><span/></p></div></body></tt>)",
                             {}, 5000, live);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &cleared->packet, nullptr), KIRINO_OK);
    CHECK_GT(kirino_caption_snapshot_view(b62::select(c.get(), 3000).get())->text_size, 0u);
    CHECK_EQ(kirino_caption_snapshot_view(b62::select(c.get(), 6000).get())->text_size, 0u);
  }
}

// In segment operation each document replaces the previous segment. A cue
// with no end lasts until the next document, and an earlier document's cues
// after a later document starts no longer apply.
static void b62_segment_documents_replace_earlier_ones() {
  const auto document = [](const std::string &timing, const char *text) {
    return b62::head + R"(ttp:extent="1920px 1080px"><head><layout>
 <region xml:id="r" tts:origin="0px 0px" tts:extent="1920px 1080px"/></layout></head>
 <body><div><p region="r" )" +
           timing + "><span>" + text + "</span></p></div></body></tt>";
  };
  const auto text = [](KirinoCaption *c, int64_t at) {
    const auto s = b62::select(c, at);
    const auto *v = kirino_caption_snapshot_view(s.get());
    return std::string(v->text ? v->text : "", v->text ? v->text_size : 0);
  };
  b62::Timing segment{};
  segment.operation_mode = 1;
  segment.timing_mode = 8;
  {
    auto c = b62::store();
    auto open = b62::unit(document(R"(begin="0s")", "続く"), {}, 1000, segment);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &open->packet, nullptr), KIRINO_OK);
    CHECK(text(c.get(), 7000).find("続く") != std::string::npos);
    auto next = b62::unit(document(R"(begin="0s" end="2s")", "次"), {}, 10000, segment);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &next->packet, nullptr), KIRINO_OK);
    CHECK(text(c.get(), 9000).find("続く") != std::string::npos);
    CHECK(text(c.get(), 11000).find("次") != std::string::npos);
    CHECK(text(c.get(), 13000).empty());
  }
  {
    auto c = b62::store();
    auto first = b62::unit(document(R"(begin="0s" end="10s")", "前"), {}, 0, segment);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &first->packet, nullptr), KIRINO_OK);
    auto second = b62::unit(document(R"(begin="0s" end="8s")", "後"), {}, 5000, segment);
    CHECK_EQ(kirino_caption_feed_at(c.get(), &second->packet, nullptr), KIRINO_OK);
    CHECK(text(c.get(), 3000).find("前") != std::string::npos);
    CHECK(text(c.get(), 6000).find("後") != std::string::npos);
    CHECK(text(c.get(), 11000).find("後") != std::string::npos);
    CHECK(text(c.get(), 14000).empty());
  }
}

static void b62_segment_replacement_keeps_capacity() {
  auto c = b62::store();
  for (int n = 0; n < 12; ++n) {
    const auto label = std::to_string(n);
    auto unit =
        b62::unit(b62::head + R"(ttp:extent="1920px 1080px">
 <head><layout><region xml:id="r" tts:origin="0px 0px" tts:extent="1920px 1080px"/></layout></head>
 <body><div><p region="r" begin="0s" end="2s">)" +
                  label + R"(</p><p region="r" begin="2s" end="4s">next</p></div></body></tt>)");
    CHECK_EQ(kirino_caption_feed_at(c.get(), &unit->packet, nullptr), KIRINO_OK);
    auto snapshot = b62::select(c.get(), 500);
    const auto &view = *kirino_caption_snapshot_view(snapshot.get());
    CHECK_EQ(view.state, KIRINO_CAPTION_AVAILABLE);
    CHECK_EQ(std::string(view.text, view.text_size), label);
  }
}

int main() {
  int failures = 0;
  for (auto &[name, test] : std::vector<std::pair<const char *, std::function<void()>>>{
           {"profile_c_format_15_decodes_text", profile_c_format_15_decodes_text},
           {"profile_c_pre_management_class_b_preserves_tags",
            profile_c_pre_management_class_b_preserves_tags},
           {"profile_c_drcs_budget_and_reset", profile_c_drcs_budget_and_reset},
           {"profile_c_statements_reset_position_color_and_drcs",
            profile_c_statements_reset_position_color_and_drcs},
           {"caption_formats_are_profile_scoped", caption_formats_are_profile_scoped},
           {"profile_c_track_is_selectable", profile_c_track_is_selectable},
           {"unknown_profile_is_invalid", unknown_profile_is_invalid},
           {"content_cursor_tracks_boundaries_without_snapshot_capacity",
            content_cursor_tracks_boundaries_without_snapshot_capacity},
           {"content_cursor_includes_timed_end_and_selection_scope",
            content_cursor_includes_timed_end_and_selection_scope},
           {"metadata_and_native_snapshots_share_one_budget",
            metadata_and_native_snapshots_share_one_budget},
           {"msz_alphanumerics_fit_cell", msz_alphanumerics_fit_cell},
           {"timeline_ownership", timeline_ownership},
           {"same_snapshot_4k_and_video_raster", same_snapshot_4k_and_video_raster},
           {"canvas_limits_and_overflow", canvas_limits_and_overflow},
           {"font_priority_and_default_restore", font_priority_and_default_restore},
           {"shared_4k_budget_overlap", shared_4k_budget_overlap},
           {"font_fallback_rechecks_priority_per_glyph", font_fallback_rechecks_priority_per_glyph},
           {"snapshot_survives_read_ahead_reset_destroy",
            snapshot_survives_read_ahead_reset_destroy},
           {"retained_snapshot_limit_recovers_after_release",
            retained_snapshot_limit_recovers_after_release},
           {"ten_thousand_document_updates_keep_retained_pixels",
            ten_thousand_document_updates_keep_retained_pixels},
           {"missing_drcs_is_not_complete_text", missing_drcs_is_not_complete_text},
           {"independent_plane_language_state", independent_plane_language_state},
           {"superimpose_pending_clock_recovers_without_reset",
            superimpose_pending_clock_recovers_without_reset},
           {"superimpose_late_anchor_remains_owned", superimpose_late_anchor_remains_owned},
           {"superimpose_free_real_offset_and_midnight", superimpose_free_real_offset_and_midnight},
           {"advance_reclaims_unselected_language_history",
            advance_reclaims_unselected_language_history},
           {"future_selection_preserves_current_documents",
            future_selection_preserves_current_documents},
           {"future_selection_cannot_reclaim_document_capacity",
            future_selection_cannot_reclaim_document_capacity},
           {"clock_watermark_rejects_invalid_stale_and_backward_times",
            clock_watermark_rejects_invalid_stale_and_backward_times},
           {"non_destructive_selection_respects_document_byte_limits",
            non_destructive_selection_respects_document_byte_limits},
           {"malformed_fragments", malformed_and_fragments},
           {"complete_group_extent_crc",
            complete_caption_bodies_ignore_crc_and_bounded_trailing_bytes},
           {"optional_drcs_isolation",
            invalid_optional_drcs_cannot_suppress_text_or_leak_partial_definitions},
           {"management_optional_replay", bounded_management_units_and_crc_preserve_replay},
           {"ordinary_timing_fallback", ordinary_caption_timing_errors_fall_back_only_to_valid_pes},
           {"language_drcs", language_and_drcs},
           {"premultiplication", colors_and_premultiplication},
           {"limits", limits},
           {"public_demux_payload", public_demux_payload},
           {"superimpose_demux_without_pts", superimpose_demux_without_pts},
           {"clear_releases_history", clear_releases_history},
           {"partial_context_limit", partial_context_limit},
           {"replacement_fragment_time", replacement_fragment_time},
           {"oversized_character", oversized_character},
           {"b62_ruby_sidecar_is_shared_and_charged_once",
            b62_ruby_sidecar_is_shared_and_charged_once},
           {"b62_background_image_only_cues_render", b62_background_image_only_cues_render},
           {"b62_external_references_are_refused", b62_external_references_are_refused},
           {"b62_live_empty_document_clears", b62_live_empty_document_clears},
           {"b62_segment_documents_replace_earlier_ones",
            b62_segment_documents_replace_earlier_ones},
           {"b62_segment_replacement_keeps_capacity", b62_segment_replacement_keeps_capacity},
           {"b62_timing_modes_place_or_refuse_documents",
            b62_timing_modes_place_or_refuse_documents},
           {"b62_snapshot_reports_the_subtitle_tag", b62_snapshot_reports_the_subtitle_tag},
           {"b62_resources_scope_to_their_mpu", b62_resources_scope_to_their_mpu},
           {"b62_selection_ignores_b24_language_tag", b62_selection_ignores_b24_language_tag},
           {"b62_large_sidecar_renders_within_budget", b62_large_sidecar_renders_within_budget},
           {"b62_full_plane_region_renders_at_8k", b62_full_plane_region_renders_at_8k},
           {"b62_broadcast_regions_fit_their_text", b62_broadcast_regions_fit_their_text},
           {"fitted_regions_keep_the_whole_text", fitted_regions_keep_the_whole_text},
           {"b62_duplicates_compare_geometry_sidecar_and_history",
            b62_duplicates_compare_geometry_sidecar_and_history}}) {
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
