// SPDX-License-Identifier: MPL-2.0
#include "si_fixture.hpp"
#include <functional>
#include <iostream>
using namespace si_test;
void catalog_tests();
void oneseg_si_tests();
void text_tests();
void pat_conflict_test();
void program_table_reserved_fields_preserve_tracks();
void program_table_syntax_and_descriptor_bounds_remain_required();
void malformed_optional_pmt_descriptors_preserve_tracks();
void iso639_trailing_bytes_preserve_complete_languages();
void repeated_pmt_descriptors_preserve_first_valid_metadata();
void stream_identifier_precedes_audio_component_tag();
void repeated_component_tags_keep_distinct_track_identities();
void repeated_elementary_pids_preserve_first_definition();
void multisection_pmt_repeated_metadata_preserves_tracks();

static void wrappers_and_offsets() {
  for (size_t stride : {188, 192, 204}) {
    Input input;
    input.add(0, pat());
    input.add(0x100, pmt());
    input.add(0x11, sdt());
    auto expected = input.add(0x12, eit());
    input.add(0x12, eit(1));
    input.add(0x14, tot());
    auto bytes = wrap(input.bytes, stride);
    auto a = analysis();
    for (size_t pos = 0; pos < bytes.size();) {
      size_t n = std::min(size_t(7), bytes.size() - pos);
      CHECK_EQ(kirino_analysis_feed(a.get(), bytes.data() + pos, n, 900 + pos), KIRINO_OK);
      pos += n;
    }
    auto s = snapshot(a.get());
    auto &v = view(s);
    CHECK_EQ(v.event_count, 2);
    CHECK_EQ(v.events[0].event_id, 1000);
    CHECK_EQ(v.events[0].observed_offset,
             900 + (expected / 188) * stride + (stride == 192 ? 4 : 0) + 5);
    CHECK_EQ(v.inventory_state, KIRINO_SI_COMPLETE);
    CHECK_EQ(v.components_state, KIRINO_SI_COMPLETE);
    CHECK_EQ(v.sdt_state, KIRINO_SI_COMPLETE);
    CHECK_EQ(v.eit_state, KIRINO_SI_COMPLETE);
  }
}

static void split_pointer_and_gaps() {
  Input i;
  i.add(0, pat());
  i.add(0x100, pmt());
  i.add(0x1fff, {});
  auto long_sdt = sdt(0, Bytes(180, 0xa2));
  CHECK_GT(long_sdt.size(), 183);
  auto first = packet(0x11, 0, true, std::span(long_sdt).first(183));
  i.bytes.insert(i.bytes.end(), first.begin(), first.end());
  Bytes body(long_sdt.begin() + 183, long_sdt.end());
  auto tail = body.size();
  auto second = sdt(1, {0x0e, 'Z'});
  body.insert(body.end(), second.begin(), second.end());
  auto last = packet(0x11, 1, true, body, uint8_t(tail));
  i.bytes.insert(i.bytes.end(), last.begin(), last.end());
  auto a = analysis();
  feed(a.get(), i);
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).service_count, 1);
  CHECK_EQ(view(s).services[0].name.raw_size, 2);
  CHECK_EQ(view(s).services[0].name.raw[1], 'Z');
  // A CC gap must discard a half-section instead of joining across lost bytes.
  Input gap;
  gap.add(0, pat());
  gap.add(0x100, pmt());
  gap.add(0x1fff, {});
  gap.bytes.insert(gap.bytes.end(), first.begin(), first.end());
  auto broken = packet(0x11, 3, false, std::span(long_sdt).subspan(183));
  gap.bytes.insert(gap.bytes.end(), broken.begin(), broken.end());
  auto b = analysis();
  feed(b.get(), gap);
  CHECK_EQ(kirino_analysis_finish(b.get()), KIRINO_OK);
  auto partial = snapshot(b.get());
  CHECK(view(partial).sdt_state != KIRINO_SI_COMPLETE);
}

static void eof_and_input_limit() {
  auto a = analysis();
  auto empty = snapshot(a.get());
  CHECK_EQ(view(empty).inventory_state, KIRINO_SI_MISSING);
  Input one;
  one.add(0x12, eit());
  feed(a.get(), one);
  CHECK_EQ(kirino_analysis_finish(a.get()), KIRINO_OK);
  auto s = snapshot(a.get());
  CHECK(view(s).finished);
  CHECK_EQ(view(s).eit_state, KIRINO_SI_PARTIAL);
  CHECK_EQ(view(s).event_count, 0);
  CHECK_EQ(kirino_analysis_feed(a.get(), nullptr, 0, 188), KIRINO_END);
  KirinoAnalysisConfig c{};
  c.max_input_bytes = 200;
  auto limited = analysis(&c);
  Input data;
  data.add(0, pat());
  data.pad();
  CHECK_EQ(kirino_analysis_feed(limited.get(), data.bytes.data(), data.bytes.size(), 0),
           KIRINO_LIMIT);
  auto l = snapshot(limited.get());
  CHECK_LE(view(l).input_bytes, 200);
  CHECK_EQ(view(l).terminal_status, KIRINO_LIMIT);
}

static void bounded_partial_storage() {
  KirinoAnalysisConfig config{};
  config.max_bytes = 700;
  auto a = analysis(&config);
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  auto wire = sdt(0, Bytes(180, 0xa2));
  auto partial = packet(0x11, 0, true, std::span(wire).first(183));
  input.bytes.insert(input.bytes.end(), partial.begin(), partial.end());
  CHECK_EQ(kirino_analysis_feed(a.get(), input.bytes.data(), input.bytes.size(), 0), KIRINO_LIMIT);
  auto s = snapshot(a.get());
  CHECK_LE(view(s).retained_bytes, config.max_bytes);
}

static void unfinished_section_is_partial() {
  Input input;
  input.add(0, pat());
  input.add(0x100, pmt());
  auto wire = sdt(0, Bytes(180, 0xa2));
  auto partial = packet(0x11, 0, true, std::span(wire).first(183));
  input.bytes.insert(input.bytes.end(), partial.begin(), partial.end());
  auto a = analysis();
  feed(a.get(), input);
  CHECK_EQ(kirino_analysis_finish(a.get()), KIRINO_OK);
  auto result = snapshot(a.get());
  CHECK_EQ(view(result).sdt_state, KIRINO_SI_PARTIAL);
}

static void conflicting_version_stays_invalid() {
  Input initial;
  initial.add(0x12, eit());
  initial.pad();
  auto a = analysis();
  feed(a.get(), initial);
  uint64_t offset = initial.bytes.size();
  auto conflict = eit();
  conflict[15] ^= 1;
  conflict.resize(conflict.size() - 4);
  checksum(conflict);
  for (const auto &wire : {conflict, eit(), eit(1)}) {
    Input update;
    update.cc[0x12] = uint8_t(1 + (offset / 188));
    update.add(0x12, wire);
    feed(a.get(), update, offset);
    offset += 188;
  }
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).event_count, 0);
  CHECK_EQ(view(s).eit_state, KIRINO_SI_INVALID);
}

int main() {
  int failures = 0;
  for (const auto &[name, run] : std::vector<std::pair<const char *, std::function<void()>>>{
           {"wrappers_and_offsets", wrappers_and_offsets},
           {"split_pointer_and_gaps", split_pointer_and_gaps},
           {"eof_and_input_limit", eof_and_input_limit},
           {"bounded_partial_storage", bounded_partial_storage},
           {"unfinished_section_is_partial", unfinished_section_is_partial},
           {"conflicting_version_stays_invalid", conflicting_version_stays_invalid},
           {"pat_conflict", pat_conflict_test},
           {"program_table_reserved_fields_preserve_tracks",
            program_table_reserved_fields_preserve_tracks},
           {"program_table_syntax_and_descriptor_bounds_remain_required",
            program_table_syntax_and_descriptor_bounds_remain_required},
           {"malformed_optional_pmt_descriptors_preserve_tracks",
            malformed_optional_pmt_descriptors_preserve_tracks},
           {"iso639_trailing_bytes_preserve_complete_languages",
            iso639_trailing_bytes_preserve_complete_languages},
           {"repeated_pmt_descriptors_preserve_first_valid_metadata",
            repeated_pmt_descriptors_preserve_first_valid_metadata},
           {"stream_identifier_precedes_audio_component_tag",
            stream_identifier_precedes_audio_component_tag},
           {"repeated_component_tags_keep_distinct_track_identities",
            repeated_component_tags_keep_distinct_track_identities},
           {"repeated_elementary_pids_preserve_first_definition",
            repeated_elementary_pids_preserve_first_definition},
           {"multisection_pmt_repeated_metadata_preserves_tracks",
            multisection_pmt_repeated_metadata_preserves_tracks},
           {"catalog", catalog_tests},
           {"oneseg", oneseg_si_tests},
           {"text", text_tests}}) {
    try {
      run();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &e) {
      ++failures;
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
  }
  return failures ? 1 : 0;
}
