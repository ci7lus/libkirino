// SPDX-License-Identifier: MPL-2.0
#include "dvr/limits.hpp"
#include "dvr_writer_fixture.hpp"
#include "failing_new.hpp"
#include <iostream>
using namespace dvr_test;

KirinoReadResult drain_reader(KirinoDVRReader *reader, uint64_t &total) {
  auto source = kirino_dvr_reader_source(reader);
  uint8_t bytes[1024];
  KirinoReadResult result{};
  do {
    result = source.read(source.context, bytes, sizeof bytes);
    total += result.count;
  } while (result.status == KIRINO_OK);
  return result;
}

void test_index_capacity_drains_retained_history_to_eof() {
  auto limits = write_limits();
  limits.max_index_entries = 8;
  Archive a(limits);
  Directory dir;
  auto saved = a.input.bytes;
  KirinoTSWriteJob *export_job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &export_job,
                                    nullptr),
           KIRINO_OK);
  KirinoDVRSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, nullptr), KIRINO_OK);
  auto position = a.range.begin;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &position, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  KirinoDVRWindowResult window{};
  CHECK_EQ(enter_window(a.handle, &position, &window, nullptr), KIRINO_OK);
  for (uint64_t n = 0; n < 10; ++n) {
    a.input.headers();
    a.input.pcr(600000 + n * 90000);
    a.input.pes(600000 + n * 90000, mpeg2());
  }
  a.feed();
  KirinoDVRStatus state{};
  CHECK_EQ(kirino_dvr_status(a.handle, &state), KIRINO_OK);
  CHECK_EQ(state.window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(state.window.reason, KIRINO_DVR_LIMIT);
  CHECK_EQ(state.last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
  CHECK(!state.finished);
  CHECK_EQ(state.last_history_end.detail.resource.kind, KIRINO_DVR_RESOURCE_INDEX);
  CHECK_EQ(state.last_history_end.detail.resource.unit, KIRINO_DVR_UNIT_COUNT);
  CHECK_EQ(state.last_history_end.detail.resource.requested, 1u);
  CHECK_EQ(state.last_history_end.detail.resource.used, 8u);
  CHECK_EQ(state.last_history_end.detail.resource.limit, 8u);
  CHECK_EQ(kirino_dvr_finish(a.handle, KIRINO_DVR_INPUT_FAILED, nullptr), KIRINO_OK);
  uint64_t total = 0;
  auto result = drain_reader(reader.reader, total);
  CHECK_GT(total, 0u);
  CHECK_EQ(total + reader.clock.bootstrap_begin, state.window.accepted_end);
  CHECK_EQ(result.status, KIRINO_END);
  CHECK_EQ(kirino_dvr_reader_reason(reader.reader), KIRINO_DVR_LIMIT);
  CHECK_EQ(kirino_dvr_snapshot_view(snapshot)->dvr_id, state.dvr_id);
  CHECK_EQ(kirino_dvr_snapshot_view(snapshot)->range_count, 1u);
  auto result_export = drain(export_job);
  CHECK_EQ(kirino_ts_write_result_view(result_export)->end, KIRINO_TS_COMPLETED);
  CHECK_EQ(read_file(dir.file()), saved);
  kirino_ts_write_result_release(result_export);
  kirino_ts_write_job_release(export_job);
  kirino_dvr_snapshot_release(snapshot);
  kirino_dvr_reader_release(reader.reader);
}

void test_byte_capacity_drains_retained_history_to_eof(KirinoDVRResourceKind kind) {
  auto limits = write_limits();
  limits.max_index_entries = 4096;
  limits.max_index_bytes = 128 * 1024;
  limits.max_past_bytes = 188 * 512;
  limits.max_future_bytes = 188 * 4096;
  if (kind == KIRINO_DVR_RESOURCE_TOTAL) {
    limits.max_jobs = 0;
    limits.max_index_bytes = 250000;
    limits.max_past_bytes = 188 * 100;
    limits.max_future_bytes = 188 * 900;
    limits.max_total_bytes =
        kirino::dvr::budget_layout(limits).framing_bytes + limits.max_index_bytes + 32768;
  }
  Archive a(limits);
  auto position = a.range.begin;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &position, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  KirinoDVRWindowResult window{};
  CHECK_EQ(enter_window(a.handle, &position, &window, nullptr), KIRINO_OK);
  for (uint64_t n = 0; n < 1000; ++n) {
    a.input.headers();
    a.input.pcr(600000 + n * 90000);
    a.input.pes(600000 + n * 90000, mpeg2());
  }
  a.feed();
  KirinoDVRStatus state{};
  CHECK_EQ(kirino_dvr_status(a.handle, &state), KIRINO_OK);
  CHECK_EQ(state.window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(state.window.reason, KIRINO_DVR_LIMIT);
  CHECK_EQ(state.last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
  CHECK(!state.finished);
  const auto &detail = state.last_history_end.detail;
  CHECK(detail.has_resource);
  CHECK_EQ(detail.resource.kind, kind);
  CHECK_EQ(detail.resource.unit, KIRINO_DVR_UNIT_BYTES);
  CHECK_GT(detail.resource.requested, 0u);
  CHECK(detail.resource.used + detail.resource.requested > detail.resource.limit);
  CHECK_EQ(detail.resource.limit,
           kind == KIRINO_DVR_RESOURCE_TOTAL ? limits.max_total_bytes : limits.max_index_bytes);
  uint64_t total = 0;
  auto result = drain_reader(reader.reader, total);
  CHECK_GT(total, 0u);
  CHECK_EQ(result.physical_offset, state.window.accepted_end);
  CHECK_EQ(result.status, KIRINO_END);
  kirino_dvr_reader_release(reader.reader);
}

void test_history_failures_preserve_native_status() {
  for (auto status :
       {KIRINO_LIMIT, KIRINO_NO_MEMORY, KIRINO_IO_ERROR, KIRINO_CANCELLED, KIRINO_SOURCE_CHANGED})
    for (bool resource : {false, true}) {
      Archive a;
      KirinoDVRReaderResult reader{};
      CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader, nullptr), KIRINO_OK);
      CHECK(reader.reader);
      auto detail =
          kirino::dvr::failure(KIRINO_DVR_STAGE_HISTORY_PACKET, kirino::api::Error{status});
      if (resource) {
        detail.has_resource = true;
        detail.resource = {status == KIRINO_LIMIT ? KIRINO_DVR_RESOURCE_SYSTEM_ALLOCATION
                                                  : KIRINO_DVR_RESOURCE_INDEX,
                           KIRINO_DVR_UNIT_BYTES, 1, 8, 8};
      }
      a.handle->end_history(detail, a.handle->read_end());
      CHECK_EQ(a.handle->last_history_end.kind, KIRINO_DVR_HISTORY_FAILURE);
      uint64_t total = 0;
      CHECK_EQ(drain_reader(reader.reader, total).status, status);
      CHECK_GT(total, 0u);
      kirino_dvr_reader_release(reader.reader);
    }
}

void test_input_failure_drains_bytes_then_returns_io_error() {
  Archive a;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  CHECK_EQ(kirino_dvr_finish(a.handle, KIRINO_DVR_INPUT_FAILED, nullptr), KIRINO_OK);
  uint64_t total = 0;
  CHECK_EQ(drain_reader(reader.reader, total).status, KIRINO_IO_ERROR);
  CHECK_GT(total, 0u);
  CHECK_EQ(kirino_dvr_reader_reason(reader.reader), KIRINO_DVR_INPUT_FAILED);
  kirino_dvr_reader_release(reader.reader);
}

void test_history_allocation_failure_preserves_no_memory_and_recording() {
  Archive a;
  Directory dir;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  for (unsigned n = 0; n < 100; ++n)
    a.input.add(0x1fff, {});
  allocation_failure::arm(188 * 64);
  a.feed();
  CHECK_EQ(allocation_failure::next_size.load(), 0u);
  KirinoDVRStatus state{};
  CHECK_EQ(kirino_dvr_status(a.handle, &state), KIRINO_OK);
  CHECK_EQ(state.last_history_end.kind, KIRINO_DVR_HISTORY_FAILURE);
  CHECK_EQ(state.last_history_end.detail.native_status, KIRINO_NO_MEMORY);
  CHECK_EQ(state.last_history_end.detail.stage, KIRINO_DVR_STAGE_HISTORY_PACKET);
  CHECK(!state.last_history_end.detail.has_resource);
  CHECK(!state.finished);
  CHECK_EQ(state.window.reason, KIRINO_DVR_HISTORY_FAILED);
  uint64_t total = 0;
  auto tail = drain_reader(reader.reader, total);
  CHECK_GT(total, 0u);
  CHECK_EQ(tail.status, KIRINO_NO_MEMORY);
  CHECK_EQ(kirino_dvr_reader_reason(reader.reader), KIRINO_DVR_HISTORY_FAILED);
  kirino_dvr_reader_release(reader.reader);
  for (unsigned n = 0; n < 4; ++n)
    a.input.add(0x1fff, {});
  a.feed();
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_FINISHED);
  CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_history_gap_quota_failure_preserves_resource_detail() {
  auto limits = write_limits();
  limits.max_index_entries = 6;
  Archive a(limits);
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  for (unsigned n = 0; n < 7; ++n)
    a.handle->gap(a.handle->received_end);
  KirinoDVRStatus state{};
  CHECK_EQ(kirino_dvr_status(a.handle, &state), KIRINO_OK);
  const auto &detail = state.last_history_end.detail;
  CHECK_EQ(detail.native_status, KIRINO_LIMIT);
  CHECK_EQ(detail.stage, KIRINO_DVR_STAGE_HISTORY_GAP);
  CHECK(detail.has_resource);
  CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_INDEX);
  CHECK_EQ(detail.resource.unit, KIRINO_DVR_UNIT_COUNT);
  CHECK_EQ(detail.resource.limit, 6u);
  CHECK(!state.finished);
  a.input.add(0x1fff, {});
  a.feed();
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->complete_packet_bytes, 188u);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_snapshot_system_failure_is_not_a_quota_failure() {
  Archive a;
  KirinoDVRSnapshot *snapshot = nullptr;
  KirinoDVRFailureDetail detail{};
  auto before = a.handle->budget->used();
  allocation_failure::arm(sizeof(KirinoDVRSnapshot));
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, &detail), KIRINO_NO_MEMORY);
  CHECK_EQ(detail.native_status, KIRINO_NO_MEMORY);
  CHECK(!detail.has_resource);
  CHECK(!snapshot);
  CHECK_EQ(a.handle->budget->used(), before);
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, &detail), KIRINO_OK);
  CHECK_EQ(detail.native_status, KIRINO_OK);
  CHECK(!detail.has_resource);
  kirino_dvr_snapshot_release(snapshot);
}

void test_cow_allocation_failure_preserves_page_and_reservation() {
  using namespace kirino::dvr;
  const size_t charge = BytePageRing::page_size + sizeof(Page);
  const size_t history = sizeof(std::shared_ptr<Page>) + charge;
  auto budget = std::make_shared<Budget>(history + 2 * charge, KIRINO_DVR_RESOURCE_TOTAL, history);
  {
    BytePageRing ring(BytePageRing::page_size, budget);
    Bytes initial(BytePageRing::page_size, 0x11), next(BytePageRing::page_size, 0x22);
    ring.append(initial, 0);
    auto pins = ring.pin(ring.begin(), ring.end());
    const auto page = pins[0].page.get();
    const auto reservation = page->replacement.get();
    allocation_failure::arm(BytePageRing::page_size);
    bool failed = false;
    try {
      ring.append(next, ring.end());
    } catch (const std::bad_alloc &) {
      failed = true;
    }
    CHECK(failed);
    CHECK_EQ(allocation_failure::next_size.load(), 0u);
    CHECK_EQ(ring.begin(), 0u);
    CHECK_EQ(ring.end(), initial.size());
    CHECK_EQ(ring.page_at(0).get(), page);
    CHECK_EQ(page->replacement.get(), reservation);
    CHECK_EQ(budget->used(), history + charge);
    CHECK_EQ(budget->storage(), history);
    Bytes actual(initial.size());
    CHECK_EQ(ring.copy(0, actual), initial.size());
    CHECK_EQ(actual, initial);
    bool full = false;
    try {
      budget->reserve(1, LeaseKind::storage, AllocationDomain::history);
    } catch (const ResourceError &e) {
      CHECK_EQ(e.resource.kind, KIRINO_DVR_RESOURCE_HISTORY);
      CHECK_EQ(e.resource.used, history);
      full = true;
    }
    CHECK(full);
    ring.append(next, ring.end());
    CHECK_EQ(ring.copy(ring.begin(), actual), next.size());
    CHECK_EQ(actual, next);
    CHECK_EQ(Bytes(page->data.get(), page->data.get() + initial.size()), initial);
    BytePageRing::unpin(pins[0]);
    CHECK_EQ(budget->used(), history);
    CHECK_EQ(budget->storage(), history);
  }
  CHECK_EQ(budget->used(), 0u);
  CHECK_LE(budget->peak(), history + 2 * charge);
}

int main() {
  try {
    test_index_capacity_drains_retained_history_to_eof();
    test_byte_capacity_drains_retained_history_to_eof(KIRINO_DVR_RESOURCE_INDEX);
    test_byte_capacity_drains_retained_history_to_eof(KIRINO_DVR_RESOURCE_TOTAL);
    test_history_failures_preserve_native_status();
    test_input_failure_drains_bytes_then_returns_io_error();
    test_history_allocation_failure_preserves_no_memory_and_recording();
    test_history_gap_quota_failure_preserves_resource_detail();
    test_snapshot_system_failure_is_not_a_quota_failure();
    test_cow_allocation_failure_preserves_page_and_reservation();
    std::cout << "dvr_failure: 9 passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
