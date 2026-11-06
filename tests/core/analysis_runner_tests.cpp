// SPDX-License-Identifier: MPL-2.0
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include "clock_fixture.hpp"
#include "input_probe_fixture.hpp"
#include "si/si_work.hpp"
#include <future>
#include <iostream>
#include <kirino/analysis_runner.h>
#include <thread>
#include <tuple>
using namespace clock_test;
using Run = std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)>;

static Run create(input_test::Source &s, KirinoAnalysisRequest r) {
  auto callbacks = s.callbacks();
  KirinoAnalysisRun *run = nullptr;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &r, &run), KIRINO_OK);
  CHECK(run);
  return {run, kirino_analysis_run_destroy};
}

static KirinoAnalysisRunState state(KirinoAnalysisRun *r) {
  KirinoAnalysisRunState s{};
  CHECK_EQ(kirino_analysis_run_query(r, &s), KIRINO_OK);
  return s;
}

static void drive(KirinoAnalysisRun *r) {
  for (int i = 0; i < 10000 && state(r).end == KIRINO_RUN_ACTIVE; ++i)
    CHECK_EQ(kirino_analysis_run_step(r), KIRINO_OK);
  CHECK(state(r).end != KIRINO_RUN_ACTIVE);
}

static void runner_observes_complete_event_section() {
  for (bool empty : {false, true}) {
    broadcast_test::Input bytes;
    bytes.add(0, broadcast_test::pat());
    bytes.add(0x100, broadcast_test::data_pmt());
    bytes.add(0x11, broadcast_test::sdt());
    bytes.add(0x24, broadcast_test::bit());
    std::vector<std::byte> descriptor;
    if (!empty)
      for (uint8_t value : {0x40, 12, 0x12, 0x30, 2, 0, 0, 0, 0, 1, 7, 0, 9, 0xaa})
        descriptor.push_back(std::byte(value));
    auto wire = carousel_test::es_section(2, 0x123, descriptor);
    si_test::Bytes converted;
    for (auto value : wire)
      converted.push_back(std::to_integer<uint8_t>(value));
    for (size_t i = 0; i < 8; ++i)
      bytes.add(0x150, converted);
    input_test::Source source(bytes.bytes);
    source.chunk = 188;
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_DATA_EVENTS;
    auto run = create(source, request);
    drive(run.get());
    CHECK_EQ(state(run.get()).end, KIRINO_RUN_SATISFIED);
    CHECK(!state(run.get()).media_backend_started);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
    run.reset();
    auto view = kirino_analysis_result_view(result);
    CHECK(view->data_events && view->broadcast_baseline);
    CHECK(!view->media && !view->si && !view->raw);
    auto events = kirino_broadcast_event_page_view(view->data_events);
    CHECK_EQ(events->event_count, empty ? 0 : 1);
    CHECK_EQ(events->coverage.state, KIRINO_ACQUISITION_AVAILABLE);
    CHECK_EQ(kirino_broadcast_baseline_view(view->broadcast_baseline)->npt_reference_count, 0);
    kirino_analysis_result_release(result);
  }
}

static void runner_resources_pin_first_dii() {
  for (bool stale : {false, true}) {
    broadcast_test::Input bytes;
    bytes.add(0, broadcast_test::pat());
    bytes.add(0x100, broadcast_test::data_pmt());
    bytes.add(0x11, broadcast_test::sdt());
    bytes.add(0x24, broadcast_test::bit());
    std::array<std::byte, 3> payload{std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};
    auto add = [&](const auto &wire) {
      si_test::Bytes converted;
      for (auto byte : wire)
        converted.push_back(std::to_integer<uint8_t>(byte));
      bytes.add(0x150, converted);
    };
    for (size_t i = 0; i < 4; ++i) {
      add(carousel_test::dii(payload, 3, 1));
      add(carousel_test::ddb(0, payload, 1, 0));
    }
    if (stale)
      add(carousel_test::dii(payload, 3, 2));
    input_test::Source source(bytes.bytes);
    source.chunk = 188;
    KirinoModuleSelector selector{100, 7, 0x40};
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_RESOURCES | (stale ? KIRINO_INFO_RAW_SI : 0);
    request.modules = &selector;
    request.module_count = 1;
    auto run = create(source, request);
    selector.module_id = 999;
    drive(run.get());
    CHECK_EQ(state(run.get()).end, stale ? KIRINO_RUN_STALE : KIRINO_RUN_SATISFIED);
    CHECK(!state(run.get()).media_backend_started);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
    run.reset();
    auto view = kirino_analysis_result_view(result);
    CHECK_EQ(view->module_count, 1);
    CHECK(view->modules[0].has_key);
    CHECK(view->modules[0].bundle);
    CHECK_EQ(view->modules[0].key.wire_version, 1);
    KirinoResource *resource = nullptr;
    CHECK_EQ(kirino_module_bundle_resource(view->modules[0].bundle, 0, &resource), KIRINO_OK);
    kirino_analysis_result_release(result);
    const uint8_t *body = nullptr;
    size_t count = 0;
    CHECK_EQ(kirino_resource_bytes(resource, &body, &count), KIRINO_OK);
    CHECK_EQ(std::string(reinterpret_cast<const char *>(body), count), "one");
    kirino_resource_release(resource);
  }
}

static void runner_broadcast_without_media() {
  broadcast_test::Input bytes;
  bytes.add(0, broadcast_test::pat());
  bytes.add(0x100, broadcast_test::data_pmt());
  bytes.add(0x11, broadcast_test::sdt());
  for (int i = 0; i < 5; ++i)
    bytes.add(0x24, broadcast_test::bit());
  input_test::Source source(bytes.bytes);
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_APPLICATIONS;
  uint16_t service = 100;
  request.broadcast.services = &service;
  request.broadcast.service_count = 1;
  auto run = create(source, request);
  service = 999;
  drive(run.get());
  auto q = state(run.get());
  CHECK_EQ(q.end, KIRINO_RUN_SATISFIED);
  CHECK(!q.media_backend_started);
  CHECK_EQ(q.broadcast.catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(q.broadcast.raw.state, KIRINO_ACQUISITION_UNOBSERVED);
  KirinoAnalysisResult *result = nullptr;
  CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
  run.reset();
  auto view = kirino_analysis_result_view(result);
  CHECK(view->broadcast);
  CHECK(!view->si && !view->media && !view->raw);
  CHECK_EQ(kirino_broadcast_snapshot_view(view->broadcast)->services[0].service_id, 100);
  kirino_analysis_result_release(result);
  input_test::Source limited(bytes.bytes);
  request = {};
  request.information = KIRINO_INFO_RAW_SI;
  request.broadcast_limits.max_raw_bytes = 1;
  auto limited_run = create(limited, request);
  drive(limited_run.get());
  CHECK_EQ(state(limited_run.get()).end, KIRINO_RUN_RETAIN_LIMIT);
  CHECK_LE(state(limited_run.get()).retained_bytes, 16 * 1024 * 1024);
  for (bool cancel : {false, true}) {
    input_test::Source pending(bytes.bytes);
    request = {};
    request.information = KIRINO_INFO_RAW_SI;
    request.raw_request.max_sections = 32;
    if (!cancel)
      request.raw_request.deadline_uptime_ns = kirino_broadcast_uptime_ns() - 1;
    auto r = create(pending, request);
    if (cancel) {
      CHECK_EQ(kirino_analysis_run_step(r.get()), KIRINO_OK);
      CHECK_GT(state(r.get()).broadcast.raw_sequence, 0);
      kirino_analysis_run_cancel(r.get());
    }
    drive(r.get());
    CHECK_EQ(state(r.get()).end, cancel ? KIRINO_RUN_CANCELLED : KIRINO_RUN_DEADLINE);
    CHECK_EQ(kirino_analysis_run_result(r.get(), &result), KIRINO_OK);
    auto raw = kirino_raw_page_view(kirino_analysis_result_view(result)->raw);
    if (cancel) {
      CHECK(raw);
      CHECK(raw->section_count > 0);
    } else
      CHECK(!raw);
    kirino_analysis_result_release(result);
  }
}

static void si_request_and_owned_result() {
  Stream bytes;
  bytes.headers();
  bytes.program();
  bytes.utc();
  input_test::Source s(bytes.bytes);
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_SERVICES | KIRINO_INFO_EVENTS | KIRINO_INFO_BROADCAST_TIME;
  auto r = create(s, request);
  drive(r.get());
  CHECK_EQ(state(r.get()).end, KIRINO_RUN_SATISFIED);
  KirinoAnalysisResult *out = nullptr, *same = nullptr;
  CHECK_EQ(kirino_analysis_run_result(r.get(), &out), KIRINO_OK);
  CHECK_EQ(kirino_analysis_run_result(r.get(), &same), KIRINO_OK);
  CHECK_EQ(out, same);
  kirino_analysis_result_release(same);
  auto *v = kirino_analysis_result_view(out);
  CHECK(v->si);
  CHECK_EQ(kirino_si_snapshot_view(v->si)->event_count, 2u);
  auto calls = s.reads.load();
  CHECK_EQ(kirino_analysis_run_step(r.get()), KIRINO_OK);
  CHECK_EQ(s.reads.load(), calls);
  r.reset();
  CHECK_EQ(kirino_si_snapshot_view(v->si)->event_count, 2u);
  kirino_analysis_result_release(out);
}

static void limits_and_partial_eof() {
  for (auto [cap, reads, expected] :
       std::array<std::tuple<uint64_t, uint64_t, KirinoAnalysisRunEnd>, 3>{
           {{64, 100, KIRINO_RUN_BYTE_LIMIT},
            {100000, 1, KIRINO_RUN_READ_LIMIT},
            {100000, 100, KIRINO_RUN_EOF}}}) {
    Stream bytes;
    bytes.headers();
    input_test::append(bytes.bytes, input_test::ts());
    input_test::Source source(bytes.bytes);
    source.chunk = 188;
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_EVENTS;
    request.max_input_bytes = cap;
    request.max_reads = reads;
    auto r = create(source, request);
    drive(r.get());
    auto q = state(r.get());
    CHECK_EQ(q.end, expected);
    CHECK_LE(q.source_bytes, cap);
    CHECK_LE(q.source_reads, reads);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(r.get(), &result), KIRINO_OK);
    r.reset();
    auto *v = kirino_analysis_result_view(result);
    CHECK_EQ(v->state.end, expected);
    if (expected == KIRINO_RUN_EOF) {
      CHECK(v->si);
      CHECK_EQ(kirino_si_snapshot_view(v->si)->service_count, 1u);
    } else
      CHECK(!v->si);
    kirino_analysis_result_release(result);
    CHECK_EQ(source.references.load(), 0u);
  }
}

static void idle_query_observes_absolute_deadline() {
  for (unsigned n = 0; n < 8; ++n) {
    input_test::Source source(input_test::ts());
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_SERVICES;
    request.max_milliseconds = 1;
    auto r = create(source, request);
    KirinoAnalysisRunState observed{};
    do {
      observed = state(r.get());
    } while (observed.elapsed_milliseconds < 1);
    CHECK_EQ(observed.end, KIRINO_RUN_DEADLINE);
    CHECK_EQ(kirino_analysis_run_step(r.get()), KIRINO_OK);
    CHECK_EQ(source.reads.load(), 0u);
  }
}

static void blocking_deadline_cancel_and_idle() {
  for (bool cancel : {false, true}) {
    input_test::Source source;
    source.blocked = true;
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_SERVICES;
    request.max_milliseconds = cancel ? 1000 : 25;
    auto r = create(source, request);
    auto future = std::async(std::launch::async, [&] { return kirino_analysis_run_step(r.get()); });
    if (cancel) {
      for (int n = 0; n < 100 && source.reads.load() == 0; ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      CHECK_GT(source.reads.load(), 0u);
      kirino_analysis_run_cancel(r.get());
    }
    CHECK(future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK_EQ(future.get(), KIRINO_OK);
    CHECK_EQ(state(r.get()).end, cancel ? KIRINO_RUN_CANCELLED : KIRINO_RUN_DEADLINE);
    CHECK(source.cancelled);
    r.reset();
    CHECK_EQ(source.references.load(), 0u);
  }
  input_test::Source source(input_test::ts());
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_SERVICES;
  request.max_milliseconds = 10;
  auto r = create(source, request);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  CHECK_EQ(state(r.get()).end, KIRINO_RUN_DEADLINE);
  drive(r.get());
  CHECK_EQ(source.reads.load(), 0u);
}

static void unsupported_formats_and_masks() {
  for (bool mmt : {false, true}) {
    input_test::Bytes b;
    if (mmt) {
      for (auto seq : {1u, 2u}) {
        auto ip = input_test::ipv4(input_test::signalling(seq));
        input_test::seal_udp_checksums(ip);
        input_test::append(b, input_test::tlv(1, ip));
      }
    } else
      b = input_test::tlv(0xfe, {1, 2, 3});
    input_test::pad_tlv(b);
    input_test::pad_tlv(b);
    input_test::Source source(b);
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_SERVICES | KIRINO_INFO_APPLICATIONS | KIRINO_INFO_RAW_SI;
    auto r = create(source, request);
    auto count = kirino::analysis::work_counts.parse;
    drive(r.get());
    auto q = state(r.get());
    CHECK_EQ(q.end, mmt ? KIRINO_RUN_EOF : KIRINO_RUN_UNSUPPORTED);
    CHECK_EQ(q.unsupported & KIRINO_INFO_SERVICES, mmt ? 0u : uint32_t(KIRINO_INFO_SERVICES));
    CHECK_EQ(q.format.outer, KIRINO_OUTER_TLV);
    CHECK_EQ(q.format.inner, mmt ? KIRINO_INNER_MMT : KIRINO_INNER_UNKNOWN);
    if (!mmt)
      CHECK_EQ(kirino::analysis::work_counts.parse, count);
    CHECK(!q.media_backend_started);
    CHECK_EQ(q.broadcast.raw_sequence, 0);
    CHECK_EQ(q.broadcast.observed_mask, 0);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(r.get(), &result), KIRINO_OK);
    const auto &capabilities = kirino_analysis_result_view(result)->transport_capabilities;
    CHECK_EQ(capabilities.identify.state, KIRINO_CAPABILITY_AVAILABLE);
    if (mmt) {
      CHECK_EQ(capabilities.analyze.state, KIRINO_CAPABILITY_AVAILABLE);
      CHECK_EQ(capabilities.decode.state, KIRINO_CAPABILITY_PENDING);
      CHECK_EQ(capabilities.display.state, KIRINO_CAPABILITY_PENDING);
      CHECK_EQ(capabilities.save.state, KIRINO_CAPABILITY_PENDING);
      CHECK(capabilities.save.reasons & KIRINO_CAPABILITY_REASON_BOOTSTRAP);
    }
    kirino_analysis_result_release(result);
  }
  input_test::Source source;
  auto callbacks = source.callbacks();
  KirinoAnalysisRequest request{};
  KirinoAnalysisRun *r = nullptr;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &r), KIRINO_INVALID_DATA);
  request.information = KIRINO_INFO_TRACKS;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &r), KIRINO_UNSUPPORTED);
  CHECK(!r);
}

// BS8K repeats its full-header context about every 4.2 MB, so analysis that
// needs the inner format waits for it as playback preparation does.
static void late_mmt_context_identifies_the_inner_format() {
  input_test::Bytes b;
  const input_test::Bytes filler(1400, 0);
  while (b.size() < 5500 * 1024)
    input_test::append(b, input_test::tlv(3, input_test::compressed(7, 0x61, filler)));
  input_test::append(b,
                     input_test::tlv(3, input_test::compressed(7, 0x60, input_test::signalling())));
  input_test::append(
      b, input_test::tlv(3, input_test::compressed(7, 0x61, input_test::signalling(2))));
  input_test::pad_tlv(b);
  input_test::Source source(b);
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_SERVICES;
  auto r = create(source, request);
  drive(r.get());
  auto q = state(r.get());
  CHECK_EQ(q.format.outer, KIRINO_OUTER_TLV);
  CHECK_EQ(q.format.inner, KIRINO_INNER_MMT);
  CHECK_EQ(q.end, KIRINO_RUN_EOF);
}

static void unknown_codec_and_no_per_packet_snapshots() {
  Stream bytes;
  bytes.add(0, si_test::pat());
  auto pmt = si_test::pmt();
  pmt[12] = 0x10;
  pmt.resize(pmt.size() - 4);
  si_test::checksum(pmt);
  bytes.add(0x100, pmt);
  bytes.add(0x11, si_test::sdt());
  bytes.program();
  input_test::Source source(bytes.bytes);
  source.chunk = 188;
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_SERVICES | KIRINO_INFO_EVENTS;
  auto r = create(source, request);
  auto count = kirino::analysis::work_counts.collection_build;
  drive(r.get());
  CHECK_EQ(state(r.get()).end, KIRINO_RUN_SATISFIED);
  CHECK_EQ(kirino::analysis::work_counts.collection_build, count);
  auto q = state(r.get());
  CHECK_EQ(q.source_bytes, source.cursor);
  CHECK_EQ(q.source_reads, source.reads.load());
}

static void retained_limit_preserves_terminal_envelope() {
  Stream bytes;
  bytes.headers();
  for (unsigned id = 1; id < 200; ++id)
    for (unsigned n : {0, 1}) {
      auto section = si_test::eit(n);
      section[3] = uint8_t(id >> 8);
      section[4] = uint8_t(id);
      section.resize(section.size() - 4);
      si_test::checksum(section);
      bytes.add(0x12, section);
    }
  input_test::Source source(bytes.bytes);
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_BROADCAST_TIME;
  request.max_retained_bytes = 65536;
  auto r = create(source, request);
  drive(r.get());
  auto q = state(r.get());
  CHECK_EQ(q.end, KIRINO_RUN_RETAIN_LIMIT);
  CHECK_LE(q.retained_bytes, request.max_retained_bytes);
  KirinoAnalysisResult *out = nullptr;
  CHECK_EQ(kirino_analysis_run_result(r.get(), &out), KIRINO_OK);
  CHECK(out);
  r.reset();
  CHECK_EQ(kirino_analysis_result_view(out)->state.end, KIRINO_RUN_RETAIN_LIMIT);
  kirino_analysis_result_release(out);
}

static void source_failures_are_distinct() {
  for (auto failure : {KIRINO_IO_ERROR, KIRINO_SOURCE_CHANGED, KIRINO_INVALID_DATA}) {
    input_test::Source source;
    auto cb = source.callbacks();

    struct Failure {
      KirinoSource original;
      KirinoStatus status;
    };

    Failure f{cb, failure};
    auto wrapped = KirinoSource{&f,
                                [](void *p) {
                                  auto &f = *static_cast<Failure *>(p);
                                  return f.original.info(f.original.context);
                                },
                                [](void *p, uint8_t *, size_t) {
                                  return KirinoReadResult{static_cast<Failure *>(p)->status, 0, 0};
                                },
                                nullptr,
                                [](void *p) {
                                  auto &f = *static_cast<Failure *>(p);
                                  f.original.cancel(f.original.context);
                                },
                                [](void *p) {
                                  auto &f = *static_cast<Failure *>(p);
                                  f.original.retain(f.original.context);
                                },
                                [](void *p) {
                                  auto &f = *static_cast<Failure *>(p);
                                  f.original.release(f.original.context);
                                }};
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_SERVICES;
    KirinoAnalysisRun *raw = nullptr;
    CHECK_EQ(kirino_analysis_run_create(&wrapped, &request, &raw), KIRINO_OK);
    Run r(raw, kirino_analysis_run_destroy);
    drive(r.get());
    CHECK_EQ(state(r.get()).status, failure);
    CHECK_EQ(state(r.get()).end, failure == KIRINO_IO_ERROR         ? KIRINO_RUN_IO_FAILURE
                                 : failure == KIRINO_SOURCE_CHANGED ? KIRINO_RUN_SOURCE_CHANGED
                                                                    : KIRINO_RUN_INVALID_INPUT);
  }
}

static void changing_result_keeps_the_old_publication() {
  Stream bytes;
  bytes.headers();
  bytes.program();
  bytes.program(1, 'N');
  bytes.utc();
  input_test::Source source(bytes.bytes);
  source.chunk = 188;
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_BROADCAST_TIME;
  auto r = create(source, request);
  CHECK_EQ(kirino_analysis_run_step(r.get()), KIRINO_OK);
  CHECK_EQ(state(r.get()).end, KIRINO_RUN_ACTIVE);
  KirinoAnalysisResult *old = nullptr;
  CHECK_EQ(kirino_analysis_run_result(r.get(), &old), KIRINO_OK);
  auto *old_si = kirino_analysis_result_view(old)->si;
  CHECK(old_si);
  CHECK_EQ(kirino_si_snapshot_view(old_si)->event_count, 2u);
  CHECK_EQ(kirino_si_snapshot_view(old_si)->events[0].version, 0u);
  drive(r.get());
  KirinoAnalysisResult *now = nullptr;
  CHECK_EQ(kirino_analysis_run_result(r.get(), &now), KIRINO_OK);
  CHECK(now != old);
  r.reset();
  CHECK_EQ(kirino_si_snapshot_view(old_si)->events[0].version, 0u);
  CHECK_EQ(kirino_si_snapshot_view(kirino_analysis_result_view(now)->si)->events[0].version, 1u);
  kirino_analysis_result_release(old);
  kirino_analysis_result_release(now);
}

int main() {
  try {
    runner_observes_complete_event_section();
    runner_resources_pin_first_dii();
    runner_broadcast_without_media();
    si_request_and_owned_result();
    limits_and_partial_eof();
    idle_query_observes_absolute_deadline();
    blocking_deadline_cancel_and_idle();
    unsupported_formats_and_masks();
    late_mmt_context_identifies_the_inner_format();
    unknown_codec_and_no_per_packet_snapshots();
    retained_limit_preserves_terminal_envelope();
    source_failures_are_distinct();
    changing_result_keeps_the_old_publication();
    std::cout << "analysis_runner: 9/9 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
