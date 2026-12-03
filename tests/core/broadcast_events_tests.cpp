// SPDX-License-Identifier: MPL-2.0
#include "broadcast/event_authority.hpp"
#include "broadcast/event_journal.hpp"
#include "broadcast/limits.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include "check.hpp"
#include <iostream>
using namespace kirino::broadcast;
using namespace carousel_test;

static std::vector<std::byte> bytes(std::initializer_list<uint8_t> values) {
  std::vector<std::byte> out;
  for (auto value : values)
    out.push_back(std::byte(value));
  return out;
}

static auto event_descriptor(uint16_t group = 0x123) {
  auto out = bytes({0x40, 12, 0x12, 0x30, 2, 0, 0, 0, 0, 1, 7, 0, 9, 0xaa});
  out[2] = std::byte(uint8_t(group >> 4));
  out[3] = std::byte(uint8_t(group << 4));
  return out;
}

static ComponentContext context() {
  ComponentContext c;
  c.pid = 0x150;
  c.component_id = 22;
  c.data_event_id = 2;
  c.source_offset = 100;
  return c;
}

static CarouselStatus accept(EventAuthority &state, const std::vector<std::byte> &wire) {
  auto c = context();
  auto parsed = parse_dsmcc(wire, c);
  CHECK_EQ(parsed.status, CarouselStatus::accepted);
  return state.accept(wire, c, parsed.message);
}

static void reused_event_authority() {
  EventAuthority empty;
  auto zero = es_section(2, 0x123, {});
  CHECK_EQ(accept(empty, zero), CarouselStatus::accepted);
  CHECK(empty.observed());
  CHECK(empty.events().empty());
  CHECK_EQ(accept(empty, zero), CarouselStatus::duplicate);
  EventAuthority state;
  auto descriptor = event_descriptor();
  auto first = es_section(2, 0x123, descriptor, 31);
  CHECK_EQ(accept(state, first), CarouselStatus::accepted);
  CHECK_EQ(state.events().size(), 1);
  CHECK_EQ(state.events()[0].sequence, 1);
  CHECK_EQ(state.events()[0].raw_time_value, 1);
  CHECK_EQ(state.events()[0].time_kind, EventTimeKind::npt);
  CHECK_EQ(accept(state, first), CarouselStatus::duplicate);
  CHECK_EQ(state.events().size(), 1);
  descriptor.back() = std::byte{0xbb};
  auto conflict = es_section(2, 0x123, descriptor, 31);
  CHECK_EQ(accept(state, conflict), CarouselStatus::conflict);
  CHECK(state.gap());
  auto loss = state.loss_revision();
  CHECK_EQ(accept(state, conflict), CarouselStatus::conflict);
  CHECK_EQ(state.loss_revision(), loss);
  CHECK_EQ(accept(state, es_section(2, 0x123, descriptor, 0)), CarouselStatus::accepted);
  CHECK_EQ(state.events().size(), 2);
  CHECK(!state.gap());
  CHECK_EQ(accept(state, first), CarouselStatus::stale);
}

static void reused_npt_and_payload_authority() {
  auto npt = bytes({0x17, 18, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1});
  EventAuthority state;
  auto first = es_section(2, 0x123, npt, 4);
  CHECK_EQ(accept(state, first), CarouselStatus::accepted);
  CHECK_EQ(state.references().size(), 1);
  CHECK_EQ(state.baseline().size(), 1);
  npt[15] = std::byte{2};
  CHECK_EQ(accept(state, es_section(2, 0x123, npt, 5)), CarouselStatus::accepted);
  CHECK_EQ(state.references().size(), 2);
  CHECK_EQ(state.baseline().size(), 1);
  CHECK_EQ(state.baseline()[0].npt_reference, 2);
  auto limits = CarouselLimits{};
  limits.max_event_history = 2;
  limits.max_event_history_bytes = sizeof(SemanticEvent) * 2;
  EventAuthority suffix(limits);
  auto descriptor = event_descriptor(0x12c);
  auto zero = es_section(2, 0x12c, descriptor, 1, 0, 1);
  auto one = es_section(2, 0x12c, descriptor, 1, 1, 1);
  CHECK_EQ(accept(suffix, zero), CarouselStatus::accepted);
  CHECK_EQ(accept(suffix, one), CarouselStatus::accepted);
  CHECK_EQ(suffix.events().size(), 1);
  CHECK_EQ(accept(suffix, zero), CarouselStatus::duplicate);
  descriptor.back() = std::byte{0xac};
  CHECK_EQ(accept(suffix, es_section(2, 0x12c, descriptor, 1, 0, 1)), CarouselStatus::conflict);
  CHECK_EQ(suffix.events().size(), 1);
}

static void bounded_section_deduplication_and_resync() {
  auto limits = normalize_limits({});
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  KirinoObservationID observation{{9}, 3};
  EventJournal journal(budget, limits, observation, 7);
  auto c = context();
  c.observation = observation;
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{observation, 0, 0, 7};
  auto wire = es_section(2, 0x123, event_descriptor());
  CHECK_EQ(journal.accept(wire, c, stamp), CarouselStatus::accepted);
  CHECK_EQ(journal.accept(wire, c, stamp), CarouselStatus::duplicate);
  auto page = journal.page(nullptr, 16);
  CHECK_EQ(page->view.event_count, 1);
  CHECK_EQ(page->view.events[0].sequence, 1);
  CHECK_EQ(page->view.events[0].source_offset, 100);
  CHECK_EQ(page->view.events[0].descriptor_ordinal, 0);
  auto baseline = journal.cursor();
  CHECK_EQ(baseline.next_sequence, 2);
  auto operations = journal.page(&baseline, 16);
  CHECK_EQ(operations->view.event_count, 0);
  CHECK(journal.baseline().empty());
}

static void typed_event_times_and_descriptor_order() {
  auto limits = normalize_limits({});
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{c.observation, 0, 0, 7};
  for (uint8_t mode : {0x00, 0x01, 0x02, 0x03, 0x05, 0x7f}) {
    EventJournal journal(budget, limits, c.observation, 7);
    auto descriptor = event_descriptor();
    descriptor[4] = std::byte(mode);
    CHECK_EQ(journal.accept(es_section(2, 0x123, descriptor), c, stamp), CarouselStatus::accepted);
    auto page = journal.page(nullptr, 16);
    CHECK_EQ(page->view.event_count, 1);
    auto value = page->view.events[0];
    CHECK_EQ(value.time.raw_mode, mode);
    CHECK_EQ(value.time.raw_size, mode == 0x7f ? descriptor.size() : 5);
    CHECK_EQ(value.time.kind, mode == 0                ? KIRINO_BROADCAST_TIME_IMMEDIATE
                              : mode == 1 || mode == 5 ? KIRINO_BROADCAST_TIME_UTC_JST_MJD
                              : mode == 2              ? KIRINO_BROADCAST_TIME_NPT
                              : mode == 3              ? KIRINO_BROADCAST_TIME_RELATIVE
                                                       : KIRINO_BROADCAST_TIME_UNKNOWN);
  }
  EventJournal journal(budget, limits, c.observation, 7);
  auto descriptor = event_descriptor();
  auto npt = bytes({0x17, 18,   0x81, 0,    0,    0,    1,    0,    0,    0,
                    0,    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xfd});
  std::vector<std::byte> mixed = descriptor;
  mixed.insert(mixed.end(), npt.begin(), npt.end());
  mixed.insert(mixed.end(), descriptor.begin(), descriptor.end());
  CHECK_EQ(journal.accept(es_section(2, 0x123, mixed), c, stamp), CarouselStatus::accepted);
  auto page = journal.page(nullptr, 16);
  CHECK_EQ(page->view.event_count, 3);
  CHECK_EQ(page->view.events[0].descriptor_ordinal, 0);
  CHECK_EQ(page->view.events[1].descriptor_ordinal, 1);
  CHECK_EQ(page->view.events[2].descriptor_ordinal, 2);
  CHECK_EQ(page->view.events[1].sequence, 2);
  CHECK_EQ(page->view.events[1].npt.npt_reference, -1);
  CHECK_EQ(page->view.events[1].npt.scale_numerator, -2);
  CHECK_EQ(page->view.events[1].npt.scale_denominator, -3);
  CHECK(page->view.events[1].npt.post_discontinuity);
  auto baseline = journal.baseline();
  CHECK_EQ(baseline.size(), 1);
  CHECK_EQ(baseline[0].reference.sequence, 2);
  auto bad = descriptor;
  bad[4] = std::byte{1};
  bad[7] = std::byte{0x2a};
  auto before = journal.cursor();
  CHECK_EQ(journal.accept(es_section(2, 0x123, bad, 2), c, stamp), CarouselStatus::malformed);
  CHECK_EQ(journal.cursor().next_sequence, before.next_sequence);
}

static void payload_and_authority_are_independent() {
  auto limits = normalize_limits({});
  limits.max_events = 1;
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{c.observation, 0, 0, 7};
  EventJournal journal(budget, limits, c.observation, 7);
  auto zero = es_section(2, 0x123, event_descriptor(), 1, 0, 1);
  CHECK_EQ(journal.accept(zero, c, stamp), CarouselStatus::accepted);
  CHECK_EQ(journal.coverage().state, KIRINO_ACQUISITION_PARTIAL);
  auto retained = journal.page(nullptr, 16);
  CHECK_EQ(journal.accept(es_section(2, 0x123, event_descriptor(), 1, 1, 1), c, stamp),
           CarouselStatus::accepted);
  CHECK_EQ(journal.accept(zero, c, stamp), CarouselStatus::duplicate);
  auto start = retained->view.next_cursor;
  start.next_sequence = 1;
  auto page = journal.page(&start, 16);
  CHECK(page->view.gap.reasons & KIRINO_BROADCAST_GAP_EVICTED);
  CHECK_EQ(page->view.gap.first_lost_sequence, 1);
  CHECK_EQ(page->view.gap.last_lost_sequence, 1);
  CHECK_EQ(page->view.event_count, 1);
  CHECK_EQ(page->view.events[0].sequence, 2);
  CHECK_EQ(retained->view.events[0].private_bytes[0], 0xaa);
}

static void journal_failure_reasons_are_public() {
  auto limits = normalize_limits({});
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{c.observation, 0, 0, 7};
  auto descriptor = event_descriptor();
  EventJournal journal(budget, limits, c.observation, 7);
  CHECK_EQ(journal.accept(es_section(2, 0x123, descriptor), c, stamp), CarouselStatus::accepted);
  descriptor.back() = std::byte{0xbb};
  CHECK_EQ(journal.accept(es_section(2, 0x123, descriptor), c, stamp), CarouselStatus::conflict);
  CHECK(journal.coverage().reasons & KIRINO_ACQUISITION_REASON_CONFLICT);
  CHECK(journal.page(nullptr, 16)->view.gap.reasons & KIRINO_BROADCAST_GAP_INVALID);
  limits.max_dedupe_records = 1;
  EventJournal limited(budget, limits, c.observation, 7);
  CHECK_EQ(limited.accept(es_section(2, 0x123, descriptor), c, stamp),
           CarouselStatus::capacity_exceeded);
  CHECK_EQ(limited.coverage().state, KIRINO_ACQUISITION_STALE);
  CHECK(limited.coverage().reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK_EQ(limited.cursor().next_sequence, 1);
}

static void one_authority_record_can_hold_many_observations() {
  auto limits = normalize_limits({});
  limits.max_dedupe_records = 3;
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  EventJournal journal(budget, limits, c.observation, 7);
  std::vector<std::byte> descriptors;
  for (size_t i = 0; i < 10; ++i) {
    auto d = event_descriptor();
    descriptors.insert(descriptors.end(), d.begin(), d.end());
  }
  CHECK_EQ(journal.accept(es_section(2, 0x123, descriptors), c, {c.observation, 0, 0, 7}),
           CarouselStatus::accepted);
  CHECK_EQ(journal.page(nullptr, 16)->view.event_count, 10);
}

static void continuous_history_has_exact_eviction_range() {
  auto limits = normalize_limits({});
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{c.observation, 0, 0, 7};
  EventJournal journal(budget, limits, c.observation, 7);
  auto cursor = journal.cursor();
  for (size_t i = 0; i < 2049; ++i) {
    auto descriptor = event_descriptor();
    descriptor.back() = std::byte(uint8_t(i));
    CHECK_EQ(journal.accept(es_section(2, 0x123, descriptor, i & 31), c, stamp),
             CarouselStatus::accepted);
  }
  auto page = journal.page(&cursor, 1);
  CHECK_EQ(page->view.event_count, 1);
  CHECK_EQ(page->view.events[0].sequence, 2);
  CHECK(page->view.gap.reasons & KIRINO_BROADCAST_GAP_EVICTED);
  CHECK_EQ(page->view.gap.first_lost_sequence, 1);
  CHECK_EQ(page->view.gap.last_lost_sequence, 1);
  CHECK_EQ(page->view.next_cursor.next_sequence, 3);
  auto future = journal.cursor();
  CHECK_EQ(journal.page(&future, 16)->view.event_count, 0);
}

static void gaps_preserve_known_section_authority() {
  auto limits = normalize_limits({});
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{c.observation, 0, 0, 7};
  EventJournal journal(budget, limits, c.observation, 7);
  auto wire = es_section(2, 0x123, event_descriptor());
  CHECK_EQ(journal.accept(wire, c, stamp), CarouselStatus::accepted);
  auto old = journal.page(nullptr, 16);
  auto next = journal.cursor().next_sequence;
  journal.gap(KIRINO_BROADCAST_GAP_TRANSPORT);
  CHECK_EQ(journal.accept(wire, c, stamp), CarouselStatus::duplicate);
  CHECK_EQ(journal.cursor().next_sequence, next);
  auto bad = wire;
  bad.back() ^= std::byte{1};
  CHECK_EQ(journal.accept(bad, c, stamp), CarouselStatus::crc_mismatch);
  CHECK_EQ(journal.cursor().next_sequence, next);
  CHECK_EQ(old->view.events[0].private_bytes[0], 0xaa);
}

static void group_watermark_eviction_is_explicit() {
  auto limits = normalize_limits({});
  limits.max_dedupe_records = 6;
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  auto c = context();
  c.observation = {{9}, 3};
  c.request_revision = 7;
  c.service = {{9}, 100};
  c.service_id = 100;
  KirinoBroadcastStamp stamp{c.observation, 0, 0, 7};
  EventJournal journal(budget, limits, c.observation, 7);
  for (uint16_t group = 0x120; group < 0x123; ++group)
    CHECK_EQ(journal.accept(es_section(2, group, event_descriptor(group)), c, stamp),
             CarouselStatus::accepted);
  auto next = journal.cursor().next_sequence;
  CHECK_EQ(journal.accept(es_section(2, 0x120, event_descriptor(0x120)), c, stamp),
           CarouselStatus::gap);
  CHECK_EQ(journal.cursor().next_sequence, next);
  CHECK(journal.page(nullptr, 16)->view.gap.reasons & KIRINO_BROADCAST_GAP_DEDUPLICATION_LOST);
}

static void known_service_without_data_has_absent_coverage() {
  using namespace broadcast_test;
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_EVENTS | KIRINO_BROADCAST_RESOURCES);
  Input headers;
  headers.add(0, pat());
  headers.add(0x100, pmt());
  headers.add(0x11, sdt());
  headers.add(0x24, bit());
  feed(a.get(), headers);
  process(b.get());
  auto summary = query(b.get());
  CHECK_EQ(summary.events.state, KIRINO_ACQUISITION_ABSENT);
  CHECK_EQ(summary.resources.state, KIRINO_ACQUISITION_ABSENT);
}

static void event_workspace_limit_preserves_si() {
  using namespace broadcast_test;
  KirinoBroadcastLimits limits{};
  limits.max_metadata_bytes = 256 * 1024;
  auto a = analysis();
  auto b = collector(&limits);
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_EVENTS);
  Input headers;
  headers.add(0, pat());
  headers.add(0x100, data_pmt());
  headers.add(0x11, sdt());
  headers.add(0x24, bit());
  feed(a.get(), headers);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  std::vector<std::byte> descriptors;
  for (size_t i = 0; i < 256; ++i) {
    auto d = event_descriptor();
    descriptors.insert(descriptors.end(), d.begin(), d.end());
  }
  auto wire = es_section(2, 0x123, descriptors);
  si_test::Bytes converted;
  for (auto v : wire)
    converted.push_back(std::to_integer<uint8_t>(v));
  Input data;
  data.add(0x150, converted);
  feed(a.get(), data, headers.bytes.size());
  process(b.get());
  auto summary = query(b.get());
  CHECK_EQ(summary.events.state, KIRINO_ACQUISITION_STALE);
  CHECK(summary.events.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK_EQ(summary.catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  KirinoAcquisitionSummary si{};
  CHECK_EQ(kirino_analysis_query(a.get(), &si), KIRINO_OK);
  CHECK_EQ(si.components.state, KIRINO_ACQUISITION_AVAILABLE);
  KirinoBroadcastEventPage *page = nullptr;
  CHECK_EQ(kirino_broadcast_events(b.get(), nullptr, 16, &page), KIRINO_OK);
  CHECK_EQ(kirino_broadcast_event_page_view(page)->event_count, 0);
  kirino_broadcast_event_page_release(page);
}

static void event_owners_return_the_ledger_to_zero() {
  auto limits = normalize_limits({});
  auto budget = std::make_shared<BroadcastBudget>(limits.max_retained_bytes, limits.max_handles);
  std::unique_ptr<KirinoBroadcastEventPage> retained;
  {
    auto c = context();
    c.observation = {{9}, 3};
    c.request_revision = 7;
    c.service = {{9}, 100};
    c.service_id = 100;
    EventJournal journal(budget, limits, c.observation, 7);
    CHECK_EQ(journal.accept(es_section(2, 0x123, event_descriptor()), c, {c.observation, 0, 0, 7}),
             CarouselStatus::accepted);
    retained = journal.page(nullptr, 16);
  }
  CHECK_GT(budget->retained_bytes(), 0);
  CHECK_EQ(budget->handle_count(), 1);
  CHECK_EQ(retained->view.events[0].private_bytes[0], 0xaa);
  retained.reset();
  CHECK_EQ(budget->retained_bytes(), 0);
  CHECK_EQ(budget->handle_count(), 0);
}

static void collector_events_and_atomic_baseline() {
  using namespace broadcast_test;
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_EVENTS);
  Input headers;
  headers.add(0, pat());
  headers.add(0x100, data_pmt());
  headers.add(0x11, sdt());
  headers.add(0x24, bit());
  feed(a.get(), headers);
  process(b.get());
  Input data;
  auto wire = es_section(2, 0x123, event_descriptor());
  si_test::Bytes converted;
  for (auto value : wire)
    converted.push_back(std::to_integer<uint8_t>(value));
  data.add(0x150, converted);
  data.add(0x150, converted);
  feed(a.get(), data, headers.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).events.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(query(b.get()).resources.state, KIRINO_ACQUISITION_UNOBSERVED);
  KirinoBroadcastEventPage *page = nullptr;
  CHECK_EQ(kirino_broadcast_events(b.get(), nullptr, 16, &page), KIRINO_OK);
  CHECK_EQ(kirino_broadcast_event_page_view(page)->event_count, 1);
  KirinoBroadcastBaseline *baseline = nullptr;
  CHECK_EQ(kirino_broadcast_resynchronize(b.get(), &baseline), KIRINO_OK);
  auto base = kirino_broadcast_baseline_view(baseline);
  CHECK_EQ(base->state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
  CHECK_EQ(base->catalog->service_count, 1);
  CHECK_EQ(base->npt_reference_count, 0);
  auto cursor = base->cursor;
  KirinoBroadcastEventPage *future = nullptr;
  CHECK_EQ(kirino_broadcast_events(b.get(), &cursor, 16, &future), KIRINO_OK);
  CHECK_EQ(kirino_broadcast_event_page_view(future)->event_count, 0);
  kirino_broadcast_event_page_release(future);
  kirino_broadcast_baseline_release(baseline);
  Input discontinuity;
  discontinuity.cc[0x150] = 7;
  discontinuity.add(0x150, converted);
  feed(a.get(), discontinuity, uint64_t(headers.bytes.size()) + data.bytes.size());
  CHECK_EQ(query(b.get()).events.state, KIRINO_ACQUISITION_STALE);
  KirinoBroadcastEventPage *pending = nullptr;
  CHECK_EQ(kirino_broadcast_events(b.get(), &cursor, 16, &pending), KIRINO_OK);
  CHECK_EQ(kirino_broadcast_event_page_view(pending)->end, KIRINO_BROADCAST_EVENT_STALE);
  kirino_broadcast_event_page_release(pending);
  process(b.get());
  auto changed = query(b.get()).stamp.observation;
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 0, &changed), KIRINO_OK);
  KirinoBroadcastEventPage *stale = nullptr;
  CHECK_EQ(kirino_broadcast_events(b.get(), &cursor, 16, &stale), KIRINO_OK);
  CHECK_EQ(kirino_broadcast_event_page_view(stale)->end, KIRINO_BROADCAST_EVENT_STALE);
  CHECK(kirino_broadcast_event_page_view(stale)->gap.reasons & KIRINO_BROADCAST_GAP_SOURCE_CHANGED);
  kirino_broadcast_event_page_release(stale);
  a.reset();
  b.reset();
  auto view = kirino_broadcast_event_page_view(page);
  CHECK_EQ(view->events[0].private_size, 1);
  CHECK_EQ(view->events[0].private_bytes[0], 0xaa);
  kirino_broadcast_event_page_release(page);
}

static void native_event_time_projection() {
  KirinoBroadcastEventTimeView raw{};
  raw.kind = KIRINO_BROADCAST_TIME_UTC_JST_MJD;
  raw.raw_mode = 1;
  raw.raw_value = (uint64_t{40587} << 24) | 0x090000;
  auto time = kirino_broadcast_event_time_decode(raw);
  CHECK_EQ(time.kind, KIRINO_EVENT_TIME_RECORDING_UTC);
  CHECK(time.time.valid);
  CHECK_EQ(time.time.value, 0);
  KirinoEventClock clock{};
  clock.position = {0, 1, 0, true};
  clock.utc_lower = {0, 90000, 0, true};
  clock.source_offset = 200;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(time, 200, clock, nullptr, false, 0),
           KIRINO_EVENT_PENDING);
  clock.recording_utc_bounded = true;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(time, 201, clock, nullptr, false, 0),
           KIRINO_EVENT_PENDING);
  CHECK_EQ(kirino_broadcast_event_time_eligibility(time, 200, clock, nullptr, false, 0),
           KIRINO_EVENT_DUE);
  clock.paused = true;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(time, 200, clock, nullptr, false, 0),
           KIRINO_EVENT_PENDING);
  clock.paused = false;
  KirinoBroadcastEventTimeView relative{};
  relative.kind = KIRINO_BROADCAST_TIME_RELATIVE;
  relative.raw_value = 1; // One millisecond after the program origin.
  auto delay = kirino_broadcast_event_time_decode(relative);
  CHECK_EQ(delay.kind, KIRINO_EVENT_TIME_RELATIVE);
  CHECK_EQ(delay.raw_value, 1);
  clock.program_start_utc = {INT64_MAX - 1, 1, 0, true};
  clock.utc_lower = {INT64_MAX - 1, 1, 0, true};
  CHECK_EQ(kirino_broadcast_event_time_eligibility(delay, 200, clock, nullptr, false, 0),
           KIRINO_EVENT_PENDING);
  clock.utc_lower.value = INT64_MAX;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(delay, 200, clock, nullptr, false, 0),
           KIRINO_EVENT_DUE);
  time.time = {INT64_MAX, INT32_MAX, 0, true};
  clock.utc_lower = {INT64_MAX - 1, INT32_MAX, 0, true};
  CHECK_EQ(kirino_broadcast_event_time_eligibility(time, 200, clock, nullptr, false, 0),
           KIRINO_EVENT_PENDING);
  raw.raw_value |= 0x6a;
  CHECK_EQ(kirino_broadcast_event_time_decode(raw).kind, KIRINO_EVENT_TIME_UNKNOWN);
  KirinoBroadcastNPTView ref{1, false, (uint64_t{1} << 33) - 100, -100, 1, 1};
  int64_t value = 0;
  CHECK_EQ(kirino_broadcast_npt_project(ref, 100, &value), KIRINO_EVENT_DUE);
  CHECK_EQ(value, 100);
  ref.npt_reference = INT64_MAX;
  CHECK_EQ(kirino_broadcast_npt_project(ref, 100, &value), KIRINO_EVENT_UNSUPPORTED);
  ref.npt_reference = 100;
  ref.scale_numerator = -1;
  CHECK_EQ(kirino_broadcast_npt_project(ref, 100, &value), KIRINO_EVENT_DUE);
  CHECK_EQ(value, -100);
  KirinoEventTime npt{};
  npt.kind = KIRINO_EVENT_TIME_NPT;
  npt.raw_value = (uint64_t{1} << 33) - 100;
  clock.has_stc = true;
  clock.stc_90khz = 100;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(npt, 200, clock, &ref, false, 0),
           KIRINO_EVENT_DUE);
  ref.post_discontinuity = true;
  clock.interval_first_pcr_offset = 200;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(npt, 200, clock, &ref, true, 200),
           KIRINO_EVENT_PENDING);
  clock.interval_first_pcr_offset = 201;
  CHECK_EQ(kirino_broadcast_event_time_eligibility(npt, 200, clock, &ref, true, 200),
           KIRINO_EVENT_DUE);
  ref.post_discontinuity = false;
  ref.scale_denominator = 0;
  CHECK_EQ(kirino_broadcast_npt_project(ref, 100, &value), KIRINO_EVENT_UNSUPPORTED);
}

int main() {
  native_event_time_projection();
  typed_event_times_and_descriptor_order();
  payload_and_authority_are_independent();
  journal_failure_reasons_are_public();
  one_authority_record_can_hold_many_observations();
  continuous_history_has_exact_eviction_range();
  gaps_preserve_known_section_authority();
  group_watermark_eviction_is_explicit();
  known_service_without_data_has_absent_coverage();
  event_workspace_limit_preserves_si();
  event_owners_return_the_ledger_to_zero();
  collector_events_and_atomic_baseline();
  bounded_section_deduplication_and_resync();
  reused_event_authority();
  reused_npt_and_payload_authority();
  std::cout << "broadcast event authority baseline passed\n";
}
