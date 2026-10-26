// SPDX-License-Identifier: MPL-2.0
#include "broadcast/raw_journal.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include <iostream>
using namespace broadcast_test;
using namespace kirino::broadcast;

static TSSectionObservation observed(uint16_t pid, Bytes bytes, uint64_t offset) {
  TSSectionObservation out;
  out.pid = pid;
  out.source_offset = offset;
  out.completion_source_offset = offset + bytes.size();
  for (auto b : bytes)
    out.bytes.push_back(std::byte(b));
  return out;
}

static void raw_cursor_gap_and_completeness() {
  for (size_t stride : {188, 192, 204}) {
    KirinoAnalysisConfig config{};
    config.mode = KIRINO_ANALYSIS_CONTINUOUS;
    auto a = analysis(&config);
    auto b = collector();
    uint16_t pid = 0x30;
    KirinoBroadcastRequest demand{};
    demand.mask = KIRINO_BROADCAST_RAW;
    demand.raw_pids = &pid;
    demand.raw_pid_count = 1;
    CHECK_EQ(kirino_analysis_set_broadcast(a.get(), b.get(), &demand), KIRINO_OK);
    auto unknown = section(0x80, 1, 0, 0, 0, {0});
    Input original;
    for (int i = 0; i < 3; ++i)
      original.add(pid, unknown);
    auto invalid = pat();
    invalid.back() ^= 1;
    original.add(pid, invalid);
    original.add(pid, section(0x80, 1, 0, 0, 0, Bytes(250, 0)));
    original.bytes.resize(original.bytes.size() - 188);
    Input input;
    input.bytes = wrap(original.bytes, stride);
    feed(a.get(), input);
    process(b.get());
    KirinoRawRequest r{};
    r.max_sections = 64;
    r.max_bytes = 256 * 1024;
    KirinoRawPage *page = nullptr;
    CHECK_EQ(kirino_broadcast_raw(b.get(), &r, &page), KIRINO_OK);
    std::unique_ptr<KirinoRawPage, decltype(&kirino_raw_page_release)> owner(
        page, kirino_raw_page_release);
    const auto &v = *kirino_raw_page_view(page);
    CHECK_EQ(v.section_count, 3);
    CHECK(v.gap.reasons & KIRINO_BROADCAST_GAP_INVALID);
    CHECK_EQ(v.sections[0].source_offset, stride == 192 ? 9 : 5);
    CHECK_EQ(v.sections[0].completion_source_offset, v.sections[0].source_offset + unknown.size());
    CHECK(v.sections[0].complete);
    CHECK_EQ(v.sections[0].integrity, KIRINO_RAW_INTEGRITY_UNCHECKED);
    KirinoObservationID next{};
    CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 0, &next), KIRINO_OK);
    r.has_cursor = true;
    r.cursor = v.next_cursor;
    KirinoRawPage *stale = nullptr;
    CHECK_EQ(kirino_broadcast_raw(b.get(), &r, &stale), KIRINO_OK);
    CHECK_EQ(kirino_raw_page_view(stale)->end, KIRINO_RAW_STALE);
    CHECK_EQ(kirino_raw_page_view(stale)->section_count, 0);
    kirino_raw_page_release(stale);
    a.reset();
    b.reset();
    CHECK_EQ(v.sections[0].bytes[0], 0x80);
  }
}

static void replacement_rejects_old_cursor_and_uses_its_budget() {
  auto a = analysis();
  auto first = collector();
  uint16_t pid = 0x30;
  KirinoBroadcastRequest demand{};
  demand.mask = KIRINO_BROADCAST_RAW;
  demand.raw_pids = &pid;
  demand.raw_pid_count = 1;
  CHECK_EQ(kirino_analysis_set_broadcast(a.get(), first.get(), &demand), KIRINO_OK);
  process(first.get());
  KirinoRawRequest request{};
  request.max_sections = 1;
  request.max_bytes = 1024;
  KirinoRawPage *page = nullptr;
  CHECK_EQ(kirino_broadcast_raw(first.get(), &request, &page), KIRINO_OK);
  request.cursor = kirino_raw_page_view(page)->next_cursor;
  request.has_cursor = true;
  kirino_raw_page_release(page);
  auto second = collector();
  CHECK_EQ(kirino_analysis_set_broadcast(a.get(), second.get(), &demand), KIRINO_OK);
  process(second.get());
  CHECK_EQ(kirino_broadcast_raw(second.get(), &request, &page), KIRINO_OK);
  CHECK_EQ(kirino_raw_page_view(page)->end, KIRINO_RAW_STALE);
  kirino_raw_page_release(page);
  KirinoBroadcastLimits limits{};
  limits.max_retained_bytes = 1024;
  auto limited = collector(&limits);
  CHECK_EQ(kirino_analysis_set_broadcast(a.get(), limited.get(), &demand), KIRINO_OK);
  CHECK_GT(query(limited.get()).ingress_gaps, 0);
}

static void internal_history_is_not_public_handle_count() {
  KirinoBroadcastLimits limits{};
  limits.max_raw_sections = 512;
  limits.max_raw_bytes = 1024 * 1024;
  limits.max_raw_page_sections = 512;
  limits.max_raw_page_bytes = 1024 * 1024;
  auto budget = std::make_shared<BroadcastBudget>(4 * 1024 * 1024, 128);
  RawJournal journal(budget, limits, {{1}, 2}, 3);
  for (int i = 0; i < 513; ++i) {
    bool accepted = false;
    try {
      accepted = journal.append(observed(0, pat(), uint64_t(i) * 188));
    } catch (const kirino::api::Error &) {
    }
    CHECK(accepted);
  }
  KirinoRawRequest request{};
  request.max_sections = 512;
  request.max_bytes = 1024 * 1024;
  auto page = journal.read(request);
  CHECK_EQ(page->view.section_count, 512);
  CHECK_EQ(page->view.sections[0].sequence, 2);
}

static void program_table_header_variants_remain_available_as_raw() {
  for (auto wire : {pat(), pmt()}) {
    wire[1] = uint8_t((wire[1] & 0x8f) | 0x40);
    wire[5] &= 0x3f;
    wire.resize(wire.size() - 4);
    checksum(wire);
    KirinoBroadcastLimits limits{};
    limits.max_raw_sections = 2;
    limits.max_raw_bytes = 1024 * 1024;
    limits.max_raw_page_sections = 64;
    limits.max_raw_page_bytes = 256 * 1024;
    auto budget = std::make_shared<BroadcastBudget>(4 * 1024 * 1024, 128);
    RawJournal raw(budget, limits, {{1}, 2}, 3);
    CHECK(raw.append(observed(wire[0] == 0 ? 0 : 0x100, wire, 10)));
    KirinoRawRequest request{};
    request.max_sections = 2;
    request.max_bytes = 1024 * 1024;
    auto page = raw.read(request);
    CHECK_EQ(page->view.section_count, 1u);
    CHECK_EQ(page->view.sections[0].integrity, KIRINO_RAW_INTEGRITY_CHECKED);
    CHECK_EQ(page->view.sections[0].size, wire.size());
    CHECK(std::equal(wire.begin(), wire.end(), page->view.sections[0].bytes));
  }
}

int main() {
  try {
    program_table_header_variants_remain_available_as_raw();
    replacement_rejects_old_cursor_and_uses_its_budget();
    raw_cursor_gap_and_completeness();
    internal_history_is_not_public_handle_count();
    KirinoBroadcastLimits limits{};
    limits.max_raw_sections = 2;
    limits.max_raw_bytes = 1024 * 1024;
    limits.max_raw_page_sections = 64;
    limits.max_raw_page_bytes = 256 * 1024;
    auto budget = std::make_shared<BroadcastBudget>(4 * 1024 * 1024, 128);
    RawJournal raw(budget, limits, {{1}, 2}, 3);
    CHECK(raw.append(observed(0, pat(), 10)));
    CHECK(raw.append(observed(0x14, tdt(), 200)));
    KirinoRawRequest request{};
    request.has_pid = true;
    request.pid = 0x14;
    request.max_sections = 0;
    request.max_bytes = 1024 * 1024;
    auto zero = raw.read(request);
    CHECK_EQ(zero->view.section_count, 0);
    CHECK_EQ(zero->view.next_cursor.next_sequence, 2);
    request.max_sections = 1;
    request.max_bytes = 0;
    auto no_bytes = raw.read(request);
    CHECK_EQ(no_bytes->view.section_count, 0);
    CHECK_EQ(no_bytes->view.end, KIRINO_RAW_BYTE_LIMIT);
    CHECK_EQ(no_bytes->view.next_cursor.next_sequence, 2);
    request.max_bytes = 1024 * 1024;
    request.deadline_uptime_ns = kirino_broadcast_uptime_ns() - 1;
    auto expired = raw.read(request);
    CHECK_EQ(expired->view.section_count, 0);
    CHECK_EQ(expired->view.end, KIRINO_RAW_DEADLINE);
    CHECK(expired->view.has_more);
    CHECK(expired->view.coverage.state != KIRINO_ACQUISITION_ABSENT);
    request.deadline_uptime_ns = 0;
    request.has_cursor = true;
    request.cursor = zero->view.next_cursor;
    request.max_sections = 1;
    auto one = raw.read(request);
    CHECK_EQ(one->view.section_count, 1);
    CHECK_EQ(one->view.sections[0].table_id, 0x70);
    CHECK_EQ(one->view.sections[0].integrity, KIRINO_RAW_INTEGRITY_NOT_PRESENT);
    CHECK_EQ(one->view.next_cursor.next_sequence, 3);
    CHECK(raw.append(observed(0, pat(1), 400)));
    request = {};
    request.max_sections = 1;
    request.max_bytes = 1024 * 1024;
    auto partial = raw.read(request);
    CHECK(partial->view.has_more);
    CHECK(partial->view.gap.reasons & KIRINO_BROADCAST_GAP_EVICTED);
    request.has_cursor = true;
    request.cursor = partial->view.next_cursor;
    auto last = raw.read(request);
    CHECK(!last->view.has_more);
    CHECK(last->view.gap.reasons & KIRINO_BROADCAST_GAP_EVICTED);
    request.cursor = last->view.next_cursor;
    CHECK_EQ(raw.read(request)->view.gap.reasons, 0);
    auto payload = std::array{std::byte{1}};
    auto dsmcc = carousel_test::dii(payload, 1);
    Bytes dsmcc_bytes;
    for (auto value : dsmcc)
      dsmcc_bytes.push_back(std::to_integer<uint8_t>(value));
    CHECK(raw.append(observed(0x150, dsmcc_bytes, 800)));
    auto dsmcc_sequence = raw.sequence();
    dsmcc_bytes.back() ^= 1;
    CHECK(!raw.append(observed(0x150, dsmcc_bytes, 1000)));
    CHECK_EQ(raw.sequence(), dsmcc_sequence);
    auto bad_crc = pat();
    bad_crc.back() ^= 1;
    auto previous = raw.sequence();
    CHECK(!raw.append(observed(0, bad_crc, 600)));
    CHECK_EQ(raw.sequence(), previous);
    CHECK(raw.stats().losses & KIRINO_BROADCAST_GAP_INVALID);
    request.cursor.observation.acquisition_epoch = 1;
    CHECK_EQ(raw.read(request)->view.end, KIRINO_RAW_STALE);
    CHECK_EQ(one->view.sections[0].bytes[0], 0x70);
    std::cout << "Raw cursor migration checks passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
