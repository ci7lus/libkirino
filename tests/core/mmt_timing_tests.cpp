// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/clock.hpp"
#include "mmt/parser.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include <iostream>

using namespace kirino::mmt;

static void append_audio_mpu(std::vector<uint8_t> &wire, uint32_t sequence, uint64_t anchor,
                             std::optional<uint8_t> binding = std::nullopt,
                             bool declared_timescale = true, uint32_t timescale = 180000,
                             uint32_t sample_number = 0, uint8_t au_count = 1) {
  std::vector<uint8_t> descriptors;
  mmt_fixture::descriptor(descriptors, 0x8011, {0x01, 0x10});
  mmt_fixture::descriptor(descriptors, 0x8014,
                          {0xf3, 0x03, 0x01, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  mmt_fixture::timing_descriptors(descriptors, sequence, timescale, au_count, anchor, 0,
                                  declared_timescale);
  std::vector<uint8_t> body{0xfc, 2, 0, 101, 0, 0, 1};
  mmt_fixture::asset(body, 0xf310, "mp4a", descriptors);
  std::vector<uint8_t> table{0x20, 8};
  mmt_fixture::append_u16(table, body.size());
  table.insert(table.end(), body.begin(), body.end());
  const auto message = mmt_package_fixture::pa(table);
  const auto signalling =
      binding ? mmt_evidence_fixture::compressed(
                    1, 0x60, mmt_fixture::signalling_mmtp(sequence, 0, message), *binding)
              : mmt_fixture::signalling_tlv(sequence, 0, message);
  wire.insert(wire.end(), signalling.begin(), signalling.end());
  const auto media = mmt_fixture::tlv_for_mmtp(
      1, mmt_fixture::mmtp_packet(0xf310, sequence, 100U << 16U, true,
                                  mmt_fixture::mpu_payload(sequence, {0x11, 0x22}, sample_number)));
  wire.insert(wire.end(), media.begin(), media.end());
}

static void exact_source_points_round_once_on_the_common_timeline() {
  CHECK_EQ(timeline_ticks({100ULL << 32U, -1, 180000}, 100000000, 180000).value(), -1);
  CHECK_EQ(timeline_ticks({0, 1, 2}, 0, 1).value(), 1);
  CHECK_EQ(timeline_ticks({0, -1, 2}, 0, 1).value(), -1);
  CHECK_EQ(timeline_ticks({0, 0, 1}, 500000, 1).value(), -1);
  CHECK_EQ(timeline_ticks({0, 0, 1}, -500000, 1).value(), 1);
  CHECK_EQ(timeline_ticks({1ULL << 32U, -1, 3}, 0, 3).value(), 2);
  CHECK_EQ(timeline_ticks({0, 1, 3}, 0, 6).value(), 2);
  CHECK_EQ(timeline_ticks({0, INT64_MIN, 1}, 0, 1).value(), INT64_MIN);
  CHECK_EQ(timeline_ticks({0, INT64_MAX, 1}, 0, 1).value(), INT64_MAX);
  CHECK(!timeline_ticks({0, INT64_MAX, 1}, 0, 2));
  CHECK(!timeline_ticks({0, INT64_MIN, 1}, 0, 2));
  CHECK(!timeline_ticks({UINT64_MAX, INT64_MAX, 1}, 0, 1));
  CHECK(!timeline_ticks({0, 0, 0}, 0, 1));
  CHECK(!timeline_ticks({0, 0, 1}, 0, 0));
  SourceTiming timing{};
  timing.ntp = 100ULL << 32U;
  timing.timescale = 180000;
  timing.pts_offset = 3003;
  timing.dts_offset = -3003;
  timing.applied_leap_correction = 1LL << 32U;
  CHECK_EQ(timeline_ticks(native_presentation_point(timing).value(), 101000000, 180000).value(),
           3003);
  CHECK_EQ(timeline_ticks(native_decode_point(timing).value(), 101000000, 180000).value(), -3003);
  timing.applied_leap_correction = -(1LL << 32U);
  CHECK_EQ(timeline_ticks(native_presentation_point(timing).value(), 99000000, 180000).value(),
           3003);
  timing.ntp = 0;
  CHECK(!native_presentation_point(timing));
  timing.ntp = UINT64_MAX;
  timing.applied_leap_correction = 1;
  CHECK(!native_presentation_point(timing));
}

static void continued_reader_preserves_the_same_access_unit_time() {
  std::vector<uint8_t> first_wire, next_wire;
  append_audio_mpu(first_wire, 1, 100ULL << 32U);
  input_test::pad_tlv(first_wire);
  append_audio_mpu(next_wire, 2, (101ULL << 32U) + 23866);
  input_test::pad_tlv(next_wire);
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{124});
  Parser initial({{124}, 1}, ids, 1, Budget{});
  CHECK_EQ(initial.feed(first_wire, 0), KIRINO_OK);
  std::shared_ptr<const Sample> first, indexed;
  CHECK_EQ(initial.next(first), KIRINO_OK);
  const auto origin = initial.timeline_origin();
  CHECK(origin);
  CHECK_EQ(initial.feed(next_wire, first_wire.size()), KIRINO_OK);
  CHECK_EQ(initial.finish(), KIRINO_OK);
  CHECK_EQ(initial.next(indexed), KIRINO_OK);
  Parser reader({{124}, 2}, ids, 1, Budget{});
  reader.continue_timeline(*origin);
  CHECK_EQ(reader.feed(next_wire, first_wire.size()), KIRINO_OK);
  CHECK_EQ(reader.finish(), KIRINO_OK);
  std::shared_ptr<const Sample> replayed;
  CHECK_EQ(reader.next(replayed), KIRINO_OK);
  CHECK_EQ(indexed->header.input_range->begin, replayed->header.input_range->begin);
  CHECK_EQ(indexed->header.source_timing->ntp, replayed->header.source_timing->ntp);
  CHECK_EQ(indexed->header.pts.timescale, 180000);
  CHECK_EQ(indexed->header.pts.value, replayed->header.pts.value);
  CHECK_EQ(indexed->header.dts.value, replayed->header.dts.value);
  CHECK_EQ(indexed->header.pts.value, 180001);
}

static void playback_ignores_unoperated_wire_sample_numbers() {
  for (const uint32_t number : {0u, 1u, 17u}) {
    std::vector<uint8_t> wire;
    append_audio_mpu(wire, 1, 100ULL << 32U, std::nullopt, true, 180000, number);
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{124});
    Parser parser({{124}, 1}, ids, 1, Budget{});
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
    CHECK_EQ(parser.finish(), KIRINO_OK);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_OK);
    CHECK(sample->header.source_timing);
    const auto &timing = *sample->header.source_timing;
    CHECK(timing.declaration);
    CHECK_EQ(timing.declaration->value.timescale, 180000u);
    CHECK_EQ(timing.declaration->value.timestamp.ntp, 100ULL << 32U);
    CHECK_EQ(timing.declaration->value.extended.dts_pts_offsets, (std::vector<uint16_t>{0}));
    CHECK_EQ(timing.declaration->timestamp_receipt, timing.timestamp_receipt);
    CHECK_EQ(timing.sample_number.value(), number);
    CHECK_EQ(timing.access_unit_index, 0u);
    CHECK_EQ(timing.pts_offset, 0);
    CHECK_EQ(timing.dts_offset, 0);
  }
}

static void used_declaration_survives_updates_and_payload_release() {
  Budget budget;
  SampleClockInput retained;
  std::shared_ptr<const UsedMpuDeclaration> declaration;
  {
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{124});
    Parser parser({{124}, 1}, ids, 1, budget);
    std::vector<uint8_t> wire;
    append_audio_mpu(wire, 1, 100ULL << 32U, std::nullopt, true, 180000, 0, 2);
    const auto second_wire = mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(0xf310, 2, 100U << 16U, false,
                                    mmt_fixture::mpu_payload(1, {0x33, 0x44})));
    wire.insert(wire.end(), second_wire.begin(), second_wire.end());
    input_test::pad_tlv(wire);
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
    std::shared_ptr<const Sample> first, second;
    CHECK_EQ(parser.next(first), KIRINO_OK);
    CHECK_EQ(parser.next(second), KIRINO_OK);
    declaration = first->header.source_timing->declaration;
    CHECK(declaration);
    CHECK_EQ(second->header.source_timing->declaration, declaration);
    CHECK_EQ(declaration->value.extended.dts_pts_offsets.size(), 2u);
    CHECK_EQ(SampleClockInput::retain(*first, budget, retained), KIRINO_OK);
    std::vector<uint8_t> update;
    append_audio_mpu(update, 1, 100ULL << 32U);
    input_test::pad_tlv(update);
    CHECK_EQ(parser.feed(update, wire.size()), KIRINO_OK);
    CHECK_EQ(declaration->value.extended.dts_pts_offsets.size(), 2u);
    CHECK_EQ(declaration->timestamp_receipt, first->header.source_timing->timestamp_receipt);
  }
  CHECK_EQ(budget.usage(StorageKind::sample).bytes, 0u);
  CHECK_EQ(retained.header.source_timing->declaration, declaration);
  CHECK_EQ(declaration->value.extended.pts_offsets, (std::vector<uint16_t>{3000, 3000}));
  CHECK(retained.configuration);
  retained = {};
  declaration.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void decreasing_source_dts_starts_a_new_native_epoch() {
  std::vector<uint8_t> wire;
  append_audio_mpu(wire, 1, 100ULL << 32U);
  append_audio_mpu(wire, 2, 99ULL << 32U);
  auto identities = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{121});
  Parser parser({{121}, 1}, identities, 1, Budget{});
  CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  std::shared_ptr<const Sample> first, second;
  CHECK_EQ(parser.next(first), KIRINO_OK);
  CHECK_EQ(parser.next(second), KIRINO_OK);
  CHECK_EQ(first->header.observation.acquisition_epoch,
           second->header.observation.acquisition_epoch);
  CHECK_EQ(first->header.configuration_revision, second->header.configuration_revision);
  CHECK(first->header.source_timing);
  CHECK(second->header.source_timing);
  CHECK_EQ(first->header.source_timing->ntp, 100ULL << 32U);
  CHECK_EQ(second->header.source_timing->ntp, 99ULL << 32U);
  CHECK(first->header.epoch != second->header.epoch);
  CHECK(second->header.discontinuity);
}

static void source_points_preserve_fractions_and_refuse_unknown_relations() {
  constexpr uint64_t anchor = 100ULL << 32;
  CHECK_EQ(compare({anchor, 1000, 60000}, {anchor, 1, 60}).value(), 0);
  CHECK_EQ(compare({anchor, 1001, 60000}, {anchor, 1, 60}).value(), 1);
  CHECK_EQ(compare({anchor | 1, 0, 60000}, {anchor, 0, 60000}).value(), 1);
  CHECK_EQ(compare({anchor, -1, 2}, {(99ULL << 32) | (1ULL << 31), 0, 1}).value(), 0);
  CHECK_EQ(compare({0, INT64_MIN, 1}, {0, INT64_MIN + 1, 1}).value(), -1);
  CHECK(!compare({0, 0, 0}, {anchor, 0, 1}));
  CHECK(!compare({UINT64_MAX, INT64_MAX, 1}, {anchor, 0, 1}));
  CHECK(!compare({0, 0, 1}, {1ULL << 63, 0, 1}));
  SourceTiming timing{};
  CHECK(!native_decode_point(timing));
  timing.timescale = 60000;
  timing.applied_leap_correction = -1;
  CHECK(!native_decode_point(timing));
  timing.ntp = UINT64_MAX;
  timing.applied_leap_correction = 1;
  CHECK(!native_decode_point(timing));
  timing.ntp = 101ULL << 32;
  timing.dts_offset = -7;
  timing.applied_leap_correction = int64_t{1} << 32;
  auto inserted = native_decode_point(timing);
  CHECK(inserted);
  CHECK_EQ(compare(*inserted, {102ULL << 32, -7, 60000}).value(), 0);
  CHECK_EQ(timing.ntp, 101ULL << 32);
  timing.ntp = 103ULL << 32;
  timing.applied_leap_correction = -(int64_t{1} << 32);
  auto deleted = native_decode_point(timing);
  CHECK(deleted);
  CHECK_EQ(compare(*inserted, *deleted).value(), 0);
  CHECK_EQ(timing.ntp, 103ULL << 32);
}

static Sample::Header timed_header(int64_t pts, int64_t dts) {
  Sample::Header header{};
  header.observation = {{121}, 77};
  header.epoch = 77;
  header.pts = {pts, 60000, 77, true};
  header.dts = {dts, 60000, 77, true};
  header.source_timing = SourceTiming{100ULL << 32, pts, dts, 60000, 0, 0, 0};
  header.source_timing->ordinal_qualified = true;
  return header;
}

static void replaced_flow_does_not_reuse_the_previous_native_epoch() {
  auto identities = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{122});
  Parser parser({{122}, 1}, identities, 1, Budget{});
  std::vector<uint8_t> first_wire, second_wire;
  append_audio_mpu(first_wire, 1, 100ULL << 32U, 1);
  input_test::pad_tlv(first_wire);
  append_audio_mpu(second_wire, 2, 101ULL << 32U, 2);
  input_test::pad_tlv(second_wire);
  CHECK_EQ(parser.feed(first_wire, 0), KIRINO_OK);
  std::shared_ptr<const Sample> first, second;
  CHECK_EQ(parser.next(first), KIRINO_OK);
  CHECK_EQ(parser.feed(second_wire, first_wire.size()), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.next(second), KIRINO_OK);
  CHECK_EQ(first->header.track.value, second->header.track.value);
  CHECK_EQ(first->header.observation.acquisition_epoch,
           second->header.observation.acquisition_epoch);
  CHECK(first->header.epoch != second->header.epoch);
}

static void missing_source_units_remain_unknown_until_reacquired() {
  auto identities = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{123});
  Parser parser({{123}, 1}, identities, 1, Budget{});
  std::vector<uint8_t> unknown_wire, known_wire;
  append_audio_mpu(unknown_wire, 1, 100ULL << 32U, std::nullopt, false);
  input_test::pad_tlv(unknown_wire);
  append_audio_mpu(known_wire, 2, 101ULL << 32U);
  input_test::pad_tlv(known_wire);
  CHECK_EQ(parser.feed(unknown_wire, 0), KIRINO_OK);
  std::shared_ptr<const Sample> unknown, known;
  CHECK_EQ(parser.next(unknown), KIRINO_OK);
  CHECK(unknown->header.source_timing);
  CHECK_EQ(unknown->header.source_timing->timescale, 0u);
  CHECK(!unknown->header.pts.valid);
  CHECK(!unknown->header.dts.valid);
  CHECK_EQ(parser.feed(known_wire, unknown_wire.size()), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.next(known), KIRINO_OK);
  CHECK_EQ(known->header.track.value, unknown->header.track.value);
  CHECK(known->header.pts.valid);
  CHECK(known->header.dts.valid);
  CHECK_EQ(known->header.pts.timescale, 180000);
  CHECK(known->header.epoch != unknown->header.epoch);
  CHECK(!unknown->header.pts.valid);
}

static void actual_configuration_and_acquisition_changes_preserve_old_samples() {
  auto identities = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{124});
  Parser parser({{124}, 7}, identities, 1, Budget{});
  std::vector<uint8_t> initial, changed;
  append_audio_mpu(initial, 1, 100ULL << 32U);
  input_test::pad_tlv(initial);
  append_audio_mpu(changed, 2, 101ULL << 32U, std::nullopt, true, 60000);
  input_test::pad_tlv(changed);
  CHECK_EQ(parser.feed(initial, 0), KIRINO_OK);
  std::shared_ptr<const Sample> first, second, reset;
  CHECK_EQ(parser.next(first), KIRINO_OK);
  CHECK(first->header.epoch != first->header.observation.acquisition_epoch);
  CHECK_EQ(parser.feed(changed, initial.size()), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.next(second), KIRINO_OK);
  CHECK_EQ(first->header.track.value, second->header.track.value);
  CHECK(first->header.configuration_revision != second->header.configuration_revision);
  CHECK(first->header.epoch != second->header.epoch);
  CHECK_EQ(second->header.pts.timescale, 60000);
  CHECK_EQ(second->header.source_timing->timescale, 60000u);
  CHECK(second->header.discontinuity);
  CHECK_EQ(parser.reset({{124}, 8}), KIRINO_OK);
  CHECK_EQ(parser.feed(initial, 0), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.next(reset), KIRINO_OK);
  CHECK_EQ(reset->header.track.value, first->header.track.value);
  CHECK(reset->header.epoch != second->header.epoch);
  CHECK_EQ(reset->header.observation.acquisition_epoch, 8u);
  CHECK_EQ(first->header.observation.acquisition_epoch, 7u);
  CHECK_EQ(first->header.pts.timescale, 180000);
  CHECK_EQ(first->header.source_timing->ntp, 100ULL << 32U);
}

static void initial_tracks_share_epoch_and_a_late_loss_counts_a_break() {
  for (bool audio_first : {false, true}) {
    Clock clock;
    Clock::TrackState first, second, third;
    TrackConfiguration::Description config{};
    config.revision = 1;
    config.service = {{121}, 1};
    config.kind = audio_first ? KIRINO_MEDIA_AUDIO : KIRINO_MEDIA_VIDEO;
    auto a = timed_header(0, 0);
    a.discontinuity = true;
    a.discontinuity_reason = DiscontinuityReason::initial_track;
    CHECK_EQ(clock.observe(first, config, a), KIRINO_OK);
    config.kind = audio_first ? KIRINO_MEDIA_VIDEO : KIRINO_MEDIA_AUDIO;
    auto b = timed_header(1, 1);
    b.discontinuity = true;
    b.discontinuity_reason = DiscontinuityReason::initial_track;
    CHECK_EQ(clock.observe(second, config, b), KIRINO_OK);
    CHECK_EQ(a.epoch, b.epoch);
    config.kind = KIRINO_MEDIA_AUDIO;
    auto c = timed_header(2, 2);
    c.discontinuity = true;
    c.discontinuity_reason = DiscontinuityReason::initial_track;
    CHECK_EQ(clock.observe(third, config, c), KIRINO_OK);
    CHECK_EQ(c.epoch, a.epoch);
    CHECK_EQ(clock.breaks(), 0u);
    Clock::TrackState lost;
    auto gap = timed_header(3, 3);
    gap.discontinuity = true;
    gap.discontinuity_reason = DiscontinuityReason::continuity_loss;
    CHECK_EQ(clock.observe(lost, config, gap), KIRINO_OK);
    CHECK_EQ(gap.epoch, a.epoch);
    CHECK_EQ(clock.breaks(), 1u);
    CHECK_EQ(gap.timeline_breaks, 1u);
  }
}

static void loss_with_continuing_source_time_keeps_the_epoch() {
  for (int64_t resumed : {30000, 600000}) {
    Clock clock;
    Clock::TrackState video, audio;
    TrackConfiguration::Description config{};
    config.revision = 1;
    config.service = {{121}, 1};
    config.kind = KIRINO_MEDIA_VIDEO;
    auto first = timed_header(0, 0);
    first.discontinuity = true;
    first.discontinuity_reason = DiscontinuityReason::initial_track;
    CHECK_EQ(clock.observe(video, config, first), KIRINO_OK);
    config.kind = KIRINO_MEDIA_AUDIO;
    auto sound = timed_header(100, 100);
    CHECK_EQ(clock.observe(audio, config, sound), KIRINO_OK);
    CHECK_EQ(sound.epoch, first.epoch);
    config.kind = KIRINO_MEDIA_VIDEO;
    auto lost = timed_header(1001, 1001);
    lost.source_timing->ordinal_qualified = false;
    lost.discontinuity = true;
    lost.discontinuity_reason = DiscontinuityReason::continuity_loss;
    CHECK_EQ(clock.observe(video, config, lost), KIRINO_OK);
    CHECK(lost.discontinuity);
    CHECK(!lost.pts.valid);
    CHECK_EQ(lost.epoch, first.epoch);
    auto untimed = timed_header(2002, 2002);
    untimed.source_timing->ordinal_qualified = false;
    CHECK_EQ(clock.observe(video, config, untimed), KIRINO_OK);
    CHECK(!untimed.pts.valid);
    CHECK_EQ(untimed.epoch, first.epoch);
    // The next MPU head re-qualifies the track. Half a second later continues
    // the timeline; ten seconds later is a new one.
    auto head = timed_header(resumed, resumed);
    CHECK_EQ(clock.observe(video, config, head), KIRINO_OK);
    CHECK(head.pts.valid);
    CHECK_EQ(head.epoch == first.epoch, resumed == 30000);
    config.kind = KIRINO_MEDIA_AUDIO;
    auto later = timed_header(resumed + 100, resumed + 100);
    CHECK_EQ(clock.observe(audio, config, later), KIRINO_OK);
    CHECK_EQ(later.epoch, head.epoch);
  }
}

static void recovered_prebaseline_loss_is_distinct_from_new_or_unknown_loss() {
  for (unsigned cause = 0; cause < 3; ++cause) {
    Clock clock;
    Clock::TrackState audio, video;
    TrackConfiguration::Description config{};
    config.revision = 1;
    config.service = {{121}, 1};
    config.kind = KIRINO_MEDIA_AUDIO;
    auto first = timed_header(0, 0);
    first.input_range = Range{100, 110};
    CHECK_EQ(clock.observe(audio, config, first), KIRINO_OK);
    config.kind = KIRINO_MEDIA_VIDEO;
    auto late = timed_header(1, 1);
    late.input_range = Range{200, 220};
    late.source_timing->mpu_head = Range{200, 220};
    late.discontinuity = true;
    late.discontinuity_reason = DiscontinuityReason::continuity_loss;
    if (cause < 2)
      late.continuity_loss_offset = cause ? 150 : 50;
    CHECK_EQ(clock.observe(video, config, late), KIRINO_OK);
    CHECK_EQ(late.epoch, first.epoch);
    CHECK_EQ(late.timeline_breaks, cause == 0 ? 0u : 1u);
  }
}

static void declared_head_checks_rational_offsets_and_overflow() {
  auto h = timed_header(0, 0);
  h.source_timing->pts_offset = 3003;
  auto declaration = std::make_shared<UsedMpuDeclaration>();
  declaration->value = {
      60000, {1, 100ULL << 32}, {1, 1, 0, 0, {3003, 0, 0}, {1001, 1001, 1001}, true}};
  h.source_timing->declaration = declaration;
  const auto negative = declared_head(h);
  CHECK(negative);
  CHECK_EQ(negative->media.value, -33367);
  CHECK(negative->rounded);
  CHECK_EQ(h.pts.value, 0);
  CHECK_EQ(h.source_timing->pts_offset, 3003);
  h.pts = {INT64_MAX, 1, 0, true};
  CHECK(!declared_head(h));
  h.pts = {0, 60000, 0, true};
  declaration->value.timescale = 0;
  CHECK(!declared_head(h));
  declaration->value.timescale = 60000;
  declaration->value.extended.pts_offsets.clear();
  CHECK(!declared_head(h));
  declaration->value.extended.pts_offsets = {1001, 1001, 1001};
  declaration->value.extended.uniform_pts_offsets = false;
  CHECK(!declared_head(h));
}

static void reorder_and_distinct_scopes_do_not_share_old_anchors() {
  Clock clock;
  Clock::TrackState video, audio, caption;
  TrackConfiguration::Description configuration{};
  configuration.kind = KIRINO_MEDIA_VIDEO;
  configuration.revision = 1;
  configuration.service = {{121}, 1};
  uint64_t epoch = 0;
  for (const auto [pts, dts] : {std::pair<int64_t, int64_t>{3003, 0}, {1001, 1001}, {2002, 2002}}) {
    auto header = timed_header(pts, dts);
    CHECK_EQ(clock.observe(video, configuration, header), KIRINO_OK);
    if (!epoch)
      epoch = header.epoch;
    CHECK_EQ(header.epoch, epoch);
    CHECK(header.epoch != header.observation.acquisition_epoch);
    CHECK_EQ(header.pts.value, pts);
    CHECK_EQ(header.dts.value, dts);
    CHECK_EQ(header.pts.timescale, 60000);
    CHECK(!header.discontinuity);
  }
  configuration.kind = KIRINO_MEDIA_AUDIO;
  auto a = timed_header(4004, 4004);
  CHECK_EQ(clock.observe(audio, configuration, a), KIRINO_OK);
  CHECK_EQ(a.epoch, epoch);
  configuration.kind = KIRINO_MEDIA_CAPTION;
  auto c = timed_header(-1001, -1001);
  c.discontinuity = true;
  CHECK_EQ(clock.observe(caption, configuration, c), KIRINO_OK);
  CHECK_EQ(c.epoch, epoch);
  configuration.kind = KIRINO_MEDIA_VIDEO;
  auto gap = timed_header(5005, 5005);
  gap.discontinuity = true;
  CHECK_EQ(clock.observe(video, configuration, gap), KIRINO_OK);
  CHECK(gap.epoch != epoch);
  configuration.kind = KIRINO_MEDIA_AUDIO;
  auto after_gap = timed_header(1001, 1001);
  CHECK_EQ(clock.observe(audio, configuration, after_gap), KIRINO_OK);
  CHECK_EQ(after_gap.epoch, gap.epoch);
  // A lost unit leaves the ordinal unproven: no descriptor time is published
  // until a head re-qualifies the track, and both edges are discontinuities.
  auto unqualified = timed_header(2002, 2002);
  unqualified.source_timing->ordinal_qualified = false;
  CHECK_EQ(clock.observe(audio, configuration, unqualified), KIRINO_OK);
  CHECK(!unqualified.pts.valid);
  CHECK(!unqualified.dts.valid);
  CHECK(unqualified.discontinuity);
  CHECK(unqualified.epoch != gap.epoch);
  auto requalified = timed_header(3003, 3003);
  CHECK_EQ(clock.observe(audio, configuration, requalified), KIRINO_OK);
  CHECK(requalified.pts.valid);
  CHECK(requalified.discontinuity);
  CHECK(requalified.epoch != unqualified.epoch);
  // A configuration revision alone continues the timeline in decode order.
  configuration.revision = 2;
  auto reconfigured = timed_header(4004, 4004);
  CHECK_EQ(clock.observe(audio, configuration, reconfigured), KIRINO_OK);
  CHECK_EQ(reconfigured.epoch, requalified.epoch);
  CHECK(!reconfigured.discontinuity);
  // A provider-carried configuration change is not a discontinuity either.
  auto carried = timed_header(5005, 5005);
  carried.discontinuity = true;
  carried.discontinuity_reason = DiscontinuityReason::configuration_change;
  CHECK_EQ(clock.observe(audio, configuration, carried), KIRINO_OK);
  CHECK_EQ(carried.epoch, reconfigured.epoch);
  CHECK(!carried.discontinuity);
  // The same reason does not hide decode order going back.
  auto regressed = timed_header(1001, 1001);
  regressed.discontinuity = true;
  regressed.discontinuity_reason = DiscontinuityReason::configuration_change;
  CHECK_EQ(clock.observe(audio, configuration, regressed), KIRINO_OK);
  CHECK(regressed.epoch != carried.epoch);
  CHECK(regressed.discontinuity);
  configuration.service = {{121}, 2};
  Clock::TrackState another_service;
  auto other = timed_header(3003, 3003);
  CHECK_EQ(clock.observe(another_service, configuration, other), KIRINO_OK);
  CHECK(other.epoch != regressed.epoch);
  CHECK(other.discontinuity);
  const auto retained = reconfigured;
  CHECK_EQ(clock.reset(), KIRINO_OK);
  auto reset = timed_header(0, 0);
  CHECK_EQ(clock.observe(audio, configuration, reset), KIRINO_OK);
  CHECK(reset.epoch != other.epoch);
  CHECK_EQ(retained.epoch, reconfigured.epoch);
}

int main() {
  try {
    exact_source_points_round_once_on_the_common_timeline();
    continued_reader_preserves_the_same_access_unit_time();
    playback_ignores_unoperated_wire_sample_numbers();
    used_declaration_survives_updates_and_payload_release();
    decreasing_source_dts_starts_a_new_native_epoch();
    source_points_preserve_fractions_and_refuse_unknown_relations();
    initial_tracks_share_epoch_and_a_late_loss_counts_a_break();
    loss_with_continuing_source_time_keeps_the_epoch();
    recovered_prebaseline_loss_is_distinct_from_new_or_unknown_loss();
    declared_head_checks_rational_offsets_and_overflow();
    reorder_and_distinct_scopes_do_not_share_old_anchors();
    replaced_flow_does_not_reuse_the_previous_native_epoch();
    missing_source_units_remain_unknown_until_reacquired();
    actual_configuration_and_acquisition_changes_preserve_old_samples();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
