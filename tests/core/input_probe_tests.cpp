// SPDX-License-Identifier: MPL-2.0
#include "input_probe_fixture.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>
using namespace input_test;

void ts_fragmentation() {
  for (auto [stride, outer] : {std::pair{188u, KIRINO_OUTER_TS188},
                               {192u, KIRINO_OUTER_TS192},
                               {204u, KIRINO_OUTER_TS204}}) {
    Source source(ts(stride));
    source.chunk = 7;
    Input input(source);
    CHECK_EQ(input.info().state, KIRINO_INPUT_UNOBSERVED);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
    auto info = input.info();
    CHECK_EQ(info.outer, outer);
    CHECK_EQ(info.inner, KIRINO_INNER_TS);
    CHECK_EQ(info.state, KIRINO_INPUT_IDENTIFIED);
    CHECK_EQ(info.observed_profiles, uint32_t(KIRINO_IDENTIFY_TS_WRAPPERS));
    CHECK_EQ(info.end_reason, KIRINO_INPUT_END_NONE);
    CHECK_LE(info.retained_bytes, 256 * 1024);
  }
}

void leading_damage() {
  Bytes bytes{0x47, 0, 0, 0, 0x7f, 0, 0, 0, 9};
  append(bytes, ts());
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TS188);
  CHECK_EQ(input.info().leading_bytes, 9);
}

void packet_local_header_errors_do_not_hide_ts_framing() {
  for (size_t stride : {188, 192, 204}) {
    for (bool invalid_adaptation : {false, true}) {
      auto bytes = ts(stride, 30);
      for (size_t n = 4; n < 30; n += 5) {
        auto at = n * stride + (stride == 192 ? 4 : 0);
        bytes[at + 3] = invalid_adaptation ? 0x30 : 0;
        if (invalid_adaptation)
          bytes[at + 4] = 184;
      }
      for (size_t chunk : {7, 4096}) {
        Source source(bytes);
        source.chunk = chunk;
        Input input(source);
        CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
        CHECK_EQ(input.info().outer, stride == 188   ? KIRINO_OUTER_TS188
                                     : stride == 192 ? KIRINO_OUTER_TS192
                                                     : KIRINO_OUTER_TS204);
      }
    }
  }
}

void sustained_stride_resolves_a_short_competing_island() {
  auto bytes = ts(188, 5);
  append(bytes, Bytes(204, 0));
  append(bytes, ts(192, 5));
  append(bytes, Bytes(204, 0));
  append(bytes, ts(188, 32));
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TS188);
  CHECK_EQ(input.info().leading_bytes, 5u * 188 + 5u * 192 + 408u);
  auto reader = kirino_input_source(input.handle);
  Bytes replayed;
  uint8_t buffer[137];
  for (;;) {
    auto result = reader.read(reader.context, buffer, sizeof buffer);
    if (result.status == KIRINO_END)
      break;
    CHECK_EQ(result.status, KIRINO_OK);
    CHECK_EQ(result.physical_offset, replayed.size());
    replayed.insert(replayed.end(), buffer, buffer + result.count);
  }
  CHECK_EQ(replayed, bytes);
}

void four_complete_packets_are_identified_only_at_finite_eof() {
  for (size_t stride : {188, 192, 204}) {
    for (size_t chunk : {7, 4096}) {
      Source source(ts(stride, 4));
      source.chunk = chunk;
      Input input(source);
      CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
      CHECK_EQ(input.info().packet_count, 4u);
      CHECK_EQ(input.info().outer, stride == 188   ? KIRINO_OUTER_TS188
                                   : stride == 192 ? KIRINO_OUTER_TS192
                                                   : KIRINO_OUTER_TS204);
    }
    Source live(ts(stride, 4));
    live.finite = false;
    Input input(live);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_IO_ERROR);
  }
  auto bytes = ts(188, 5);
  append(bytes, Bytes(204, 0));
  append(bytes, ts(192, 5));
  Source ambiguous(bytes);
  Input input(ambiguous);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_END);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_UNKNOWN);
}

void tlv_only() {
  Bytes bytes = tlv(0xfe, {1, 2, 3});
  pad_tlv(bytes);
  pad_tlv(bytes);
  Source source(bytes);
  source.chunk = 1;
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TLV);
  CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
  CHECK_EQ(input.info().observed_profiles, uint32_t(KIRINO_IDENTIFY_TLV));
}

void udp_mmt() {
  for (bool v6 : {false, true}) {
    Bytes bytes;
    for (uint32_t seq : {1, 2})
      append(bytes, tlv(v6 ? 2 : 1, v6 ? ipv6(signalling(seq)) : ipv4(signalling(seq))));
    pad_tlv(bytes);
    Source source(bytes);
    Input input(source);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
    CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
    CHECK_EQ(input.info().observed_profiles,
             uint32_t(KIRINO_IDENTIFY_TLV | KIRINO_IDENTIFY_MMTP_V0_UDP));
  }
}

void compressed_mmt() {
  for (auto [full, next] : {std::pair{0x60, 0x61}, {0x20, 0x21}}) {
    Bytes bytes = tlv(3, compressed(7, full, signalling()));
    append(bytes, tlv(3, compressed(7, next, signalling(2))));
    pad_tlv(bytes);
    Source source(bytes);
    Input input(source);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
    CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
    CHECK_EQ(input.info().observed_profiles,
             uint32_t(KIRINO_IDENTIFY_TLV | KIRINO_IDENTIFY_MMTP_V0_HCFB));
  }
}

void mixed_mmt_profiles_are_observed_independently() {
  Bytes bytes = tlv(1, ipv4(signalling(1)));
  append(bytes, tlv(3, compressed(7, 0x20, signalling(2))));
  pad_tlv(bytes);
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
  CHECK_EQ(
      input.info().observed_profiles,
      uint32_t(KIRINO_IDENTIFY_TLV | KIRINO_IDENTIFY_MMTP_V0_UDP | KIRINO_IDENTIFY_MMTP_V0_HCFB));
}

void missing_context() {
  Bytes bytes = tlv(3, compressed(7, 0x61, signalling()));
  append(bytes, tlv(3, compressed(7, 0x61, signalling(2))));
  pad_tlv(bytes);
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TLV);
  CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
  CHECK(input.info().inner_reason & KIRINO_INNER_REASON_CONTEXT_MISSING);
  CHECK_EQ(input.info().observed_profiles, uint32_t(KIRINO_IDENTIFY_TLV));
}

// A BS8K stream sends its full-header context about every 4 MB, so the
// context can follow several megabytes of compressed packets. Identifying it
// must stay within an ordinary probe deadline.
void late_context_in_a_large_prefix() {
  Bytes bytes;
  const Bytes filler(1400, 0);
  while (bytes.size() < 5500 * 1024)
    append(bytes, tlv(3, compressed(7, 0x61, filler)));
  append(bytes, tlv(3, compressed(7, 0x60, signalling())));
  append(bytes, tlv(3, compressed(7, 0x61, signalling(2))));
  pad_tlv(bytes);
  Source source(bytes);
  KirinoInputConfig config{};
  config.wait_for_mmt_context = true;
  config.max_probe_bytes = 8 * 1024 * 1024;
  config.max_probe_milliseconds = 5000;
  Input input(source, &config);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
}

// Live BS8K reception loses a few bytes inside a TLV packet about every 4 MB.
// A context after such a break still identifies MMT.
void context_after_tlv_damage() {
  Bytes bytes;
  for (int i = 0; i < 8; ++i)
    append(bytes, tlv(3, compressed(7, 0x61, signalling(i))));
  auto damaged = tlv(0xff, Bytes(400, 0xff));
  damaged.resize(damaged.size() - 5);
  append(bytes, damaged);
  append(bytes, tlv(3, compressed(7, 0x60, signalling())));
  append(bytes, tlv(3, compressed(7, 0x61, signalling(2))));
  pad_tlv(bytes);
  Source source(bytes);
  KirinoInputConfig config{};
  config.wait_for_mmt_context = true;
  Input input(source, &config);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
}

// Joining a live BS8K stream can begin in a stretch of null TLV packets. With
// no inner evidence yet, a probe waiting for MMT context keeps reading.
void null_packets_before_mmt() {
  Bytes bytes;
  for (int i = 0; i < 4; ++i)
    append(bytes, tlv(0xff, Bytes(4297, 0xff)));
  append(bytes, tlv(3, compressed(7, 0x60, signalling())));
  append(bytes, tlv(3, compressed(7, 0x61, signalling(2))));
  pad_tlv(bytes);
  Source source(bytes);
  KirinoInputConfig config{};
  config.wait_for_mmt_context = true;
  Input input(source, &config);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
}

// Damaged live input can start with malformed inner packets. A probe waiting
// for MMT context does not decide on them alone.
void malformed_packets_before_mmt() {
  Bytes bytes;
  for (int i = 0; i < 3; ++i)
    append(bytes, tlv(2, Bytes(48, 0x11)));
  for (int i = 0; i < 4; ++i)
    append(bytes, tlv(0xff, Bytes(4297, 0xff)));
  append(bytes, tlv(3, compressed(7, 0x60, signalling())));
  append(bytes, tlv(3, compressed(7, 0x61, signalling(2))));
  pad_tlv(bytes);
  Source source(bytes);
  KirinoInputConfig config{};
  config.wait_for_mmt_context = true;
  Input input(source, &config);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_MMT);
}

void malformed_inner() {
  for (int mutation = 0; mutation != 3; ++mutation) {
    auto packet = ipv4(signalling());
    if (mutation == 0)
      packet[3] -= 1;
    if (mutation == 1)
      packet[6] = 0x20;
    if (mutation == 2)
      packet[28] = 0x40;
    Bytes bytes;
    append(bytes, tlv(1, packet));
    append(bytes, tlv(1, packet));
    pad_tlv(bytes);
    Source source(bytes);
    Input input(source);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
    CHECK_EQ(input.info().outer, KIRINO_OUTER_TLV);
    CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
  }
}

void extension_bounds() {
  auto packet = signalling();
  packet[0] = 2;
  packet.insert(packet.begin() + 12, {0, 0, 0xff, 0xff});
  Bytes bytes = tlv(1, ipv4(packet));
  auto second = bytes;
  append(bytes, second);
  pad_tlv(bytes);
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
}

void context_eviction() {
  Bytes bytes;
  for (uint16_t cid = 1; cid <= 17; ++cid)
    append(bytes, tlv(3, compressed(cid, 0x60, {0xff})));
  append(bytes, tlv(3, compressed(1, 0x61, signalling())));
  append(bytes, tlv(3, compressed(1, 0x61, signalling(2))));
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
}

void ambiguity() {
  auto bytes = ts();
  pad_tlv(bytes);
  pad_tlv(bytes);
  pad_tlv(bytes);
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_END);
  auto v = input.info();
  CHECK_EQ(v.state, KIRINO_INPUT_UNRECOGNIZED);
  CHECK(v.candidate_mask & KIRINO_CANDIDATE_TS188);
  CHECK(v.candidate_mask & KIRINO_CANDIDATE_TLV);
  CHECK_EQ(v.outer, KIRINO_OUTER_UNKNOWN);
}

void hints_do_not_override() {
  Source source(ts());
  KirinoInputConfig config{};
  config.hint_outer = KIRINO_OUTER_TLV;
  Input input(source, &config);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TS188);
  CHECK(input.info().hint_mismatch);
}

void eof_and_false_sync() {
  for (const auto &bytes :
       {Bytes{}, Bytes{0x47}, ts(188, 2), Bytes(940, 0x47), Bytes(1000, 0x47), Bytes(4096, 0x47)}) {
    Source source(bytes);
    Input input(source);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_END);
    CHECK_EQ(input.info().end_reason, KIRINO_INPUT_END_EOF);
    CHECK_EQ(input.info().state, KIRINO_INPUT_UNRECOGNIZED);
  }
}

void byte_read_limits() {
  for (bool reads : {false, true}) {
    Source source(Bytes(10000, 0));
    source.chunk = 1;
    KirinoInputConfig config{};
    config.max_probe_bytes = 7;
    config.max_probe_reads = reads ? 3 : 100;
    Input input(source, &config);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_LIMIT);
    CHECK_EQ(input.info().end_reason,
             reads ? KIRINO_INPUT_END_READ_LIMIT : KIRINO_INPUT_END_BYTE_LIMIT);
    CHECK_LE(source.reads.load(), reads ? 3u : 7u);
    CHECK_LE(input.info().retained_bytes, 7);
  }
}

void source_resource_limit_has_no_invented_probe_cause() {
  for (uint64_t reads : {1u, 100u}) {
    Source source(ts());
    auto callbacks = source.callbacks();
    callbacks.read = [](void *context, uint8_t *, size_t) {
      ++static_cast<Source *>(context)->reads;
      return KirinoReadResult{KIRINO_LIMIT, 0, 0};
    };
    KirinoInputConfig config{};
    config.max_probe_reads = reads;
    KirinoInput *raw = nullptr;
    CHECK_EQ(kirino_input_create(&callbacks, &config, &raw), KIRINO_OK);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(raw, kirino_input_release);
    CHECK_EQ(kirino_input_probe(raw), KIRINO_LIMIT);
    KirinoInputInfo info{};
    kirino_input_info(raw, &info);
    CHECK_EQ(info.end_reason, KIRINO_INPUT_END_NONE);
    CHECK_EQ(info.read_count, 1u);
    CHECK_EQ(info.observed_bytes, 0u);
    CHECK_EQ(source.reads.load(), 1u);
  }
}

void prefix_once() {
  Source source(ts(192, 100));
  source.chunk = 137;
  source.base = 4321;
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  auto reader = kirino_input_source(input.handle);
  Bytes received;
  uint8_t buffer[97];
  for (;;) {
    auto r = reader.read(reader.context, buffer, sizeof buffer);
    if (r.status == KIRINO_END)
      break;
    CHECK_EQ(r.status, KIRINO_OK);
    CHECK_EQ(r.physical_offset, 4321 + received.size());
    received.insert(received.end(), buffer, buffer + r.count);
  }
  CHECK_EQ(received, source.bytes);
  CHECK_EQ(source.seeks.load(), 0);
}

void retained_reader() {
  Source source(ts());
  {
    Input input(source);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
    auto reader = kirino_input_source(input.handle);
    reader.retain(reader.context);
    kirino_input_release(input.handle);
    input.handle = nullptr;
    uint8_t buffer[188];
    CHECK_EQ(reader.read(reader.context, buffer, 188).status, KIRINO_OK);
    CHECK_EQ(buffer[0], 0x47);
    reader.release(reader.context);
  }
  CHECK_EQ(source.references.load(), 0);
}

void deadline_cancel() {
  for (bool cancel : {false, true}) {
    Source source;
    source.blocked = true;
    source.finite = false;
    KirinoInputConfig config{};
    config.max_probe_milliseconds = cancel ? 1000 : 30;
    Input input(source, &config);
    auto probe = std::async(std::launch::async, [&] { return kirino_input_probe(input.handle); });
    if (cancel) {
      while (!source.reads)
        std::this_thread::yield();
      kirino_input_cancel(input.handle);
    }
    CHECK_EQ(probe.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    CHECK_EQ(probe.get(), cancel ? KIRINO_CANCELLED : KIRINO_LIMIT);
    CHECK_EQ(input.info().end_reason,
             cancel ? KIRINO_INPUT_END_CANCELLED : KIRINO_INPUT_END_DEADLINE);
    CHECK(source.cancelled);
  }
}

void malformed_callback() {
  Source source;
  source.oversized = true;
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_INVALID_DATA);
  CHECK_EQ(input.info().end_reason, KIRINO_INPUT_END_IO_ERROR);
}

void identity_ownership() {
  KirinoSourceIdentity *owner = nullptr;
  CHECK_EQ(kirino_source_identity_create(&owner), KIRINO_OK);
  auto id = kirino_source_identity_id(owner);
  CHECK(id.value != 0);
  Source first(ts()), second(ts());
  KirinoInputConfig config{};
  config.identity = owner;
  Input a(first, &config), b(second, &config);
  kirino_source_identity_release(owner);
  CHECK_EQ(a.info().source.value, id.value);
  CHECK_EQ(b.info().source.value, id.value);
}

void tlv_lengths_and_null_validation() {
  for (size_t length : {size_t(0), size_t(65535)}) {
    Bytes bytes;
    for (int i = 0; i != 3; ++i)
      append(bytes, tlv(0xff, Bytes(length, 0xff)));
    Source source(bytes);
    Input input(source);
    CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
    CHECK_EQ(input.info().outer, KIRINO_OUTER_TLV);
    CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
    CHECK_LE(input.info().retained_bytes, 256 * 1024);
    std::cout << "probe bounds bytes=" << input.info().observed_bytes
              << " reads=" << input.info().read_count << '\n';
  }
  Bytes bytes;
  for (int i = 0; i != 3; ++i)
    append(bytes, tlv(0xff, {0xff, 0}));
  Source invalid(bytes);
  Input input(invalid);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_END);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_UNKNOWN);
}

void unsupported_inner_profile() {
  auto body = signalling();
  body[0] = 0x40;
  Bytes bytes = tlv(1, ipv4(body));
  auto next = bytes;
  append(bytes, next);
  pad_tlv(bytes);
  Source source(bytes);
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TLV);
  CHECK_EQ(input.info().inner, KIRINO_INNER_UNKNOWN);
  CHECK(input.info().inner_reason & KIRINO_INNER_REASON_PROFILE);
}

void replay_seek_and_cancel() {
  Source source(ts());
  source.seekable = true;
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  auto reader = kirino_input_source(input.handle);
  uint8_t buffer[97];
  CHECK_EQ(reader.read(reader.context, buffer, 97).count, 97);
  auto seek = reader.seek(reader.context, 10, KIRINO_SEEK_CUR);
  CHECK_EQ(seek.status, KIRINO_OK);
  CHECK_EQ(seek.actual_offset, 107);
  auto read = reader.read(reader.context, buffer, 97);
  CHECK_EQ(read.physical_offset, 107);
  CHECK_EQ(buffer[0], 0xff);
  kirino_input_cancel(input.handle);
  CHECK_EQ(reader.read(reader.context, buffer, 97).status, KIRINO_CANCELLED);
}

void classification_is_stable() {
  Source source(ts());
  Input input(source);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  auto calls = source.reads.load();
  source.bytes.assign(source.bytes.size(), 0);
  CHECK_EQ(kirino_input_probe(input.handle), KIRINO_OK);
  CHECK_EQ(source.reads.load(), calls);
  CHECK_EQ(input.info().outer, KIRINO_OUTER_TS188);
}

int main(int argc, char **argv) {
  std::pair<const char *, void (*)()> cases[]{
      {"ts188_192_204_fragmented", ts_fragmentation},
      {"leading_damage", leading_damage},
      {"packet_local_errors", packet_local_header_errors_do_not_hide_ts_framing},
      {"sustained_stride", sustained_stride_resolves_a_short_competing_island},
      {"finite_four_packet_eof", four_complete_packets_are_identified_only_at_finite_eof},
      {"tlv_without_mmt", tlv_only},
      {"tlv_with_mmt", udp_mmt},
      {"compressed_mmt", compressed_mmt},
      {"mixed_mmt_profiles", mixed_mmt_profiles_are_observed_independently},
      {"missing_context", missing_context},
      {"late_context", late_context_in_a_large_prefix},
      {"context_after_damage", context_after_tlv_damage},
      {"null_packets_before_mmt", null_packets_before_mmt},
      {"malformed_packets_before_mmt", malformed_packets_before_mmt},
      {"malformed_inner", malformed_inner},
      {"extension_bounds", extension_bounds},
      {"context_eviction", context_eviction},
      {"ambiguous_candidates", ambiguity},
      {"hint_mismatch", hints_do_not_override},
      {"short_eof_false_sync", eof_and_false_sync},
      {"byte_read_limits", byte_read_limits},
      {"source_resource_limit", source_resource_limit_has_no_invented_probe_cause},
      {"nonseekable_prefix_once", prefix_once},
      {"retained_reader", retained_reader},
      {"deadline_cancel", deadline_cancel},
      {"invalid_callback", malformed_callback},
      {"source_identity", identity_ownership},
      {"tlv_lengths_null", tlv_lengths_and_null_validation},
      {"unsupported_profile", unsupported_inner_profile},
      {"replay_seek_cancel", replay_seek_and_cancel},
      {"stable_classification", classification_is_stable}};
  size_t failed = 0, executed = 0;
  for (auto [name, run] : cases) {
    if (argc > 1 && std::string_view(name) != argv[1])
      continue;
    ++executed;
    try {
      run();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &e) {
      ++failed;
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
  }
  std::cout << "input_probe: " << executed - failed << '/' << executed << " passed\n";
  return failed || !executed ? 1 : 0;
}
