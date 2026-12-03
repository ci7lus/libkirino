// SPDX-License-Identifier: MPL-2.0
#include "dvr/entry.hpp"
#include "dvr_writer_fixture.hpp"
#include "failing_new.hpp"
#include <iostream>
using namespace dvr_test;

void rolling(KirinoDVR *d, uint64_t id, size_t used) {
  CHECK_EQ(d->window.state, KIRINO_DVR_ROLLING);
  CHECK_EQ(d->id, id);
  CHECK_EQ(d->reader_count, 0u);
  CHECK_EQ(d->budget->used(), used);
  CHECK(!d->finished);
}

void test_entry_all_admission_failures_leave_window_rolling() {
  for (unsigned failure = 0; failure < 7; ++failure) {
    auto l = write_limits();
    l.max_future_bytes = 0;
    if (failure == 1)
      l.max_readers = 0;
    if (failure == 2)
      l.max_reader_bytes = 1;
    Archive a(l);
    if (failure == 0)
      a.handle->snapshots = std::make_shared<kirino::dvr::Budget>(1, KIRINO_DVR_RESOURCE_SNAPSHOT);
    auto pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
    std::shared_ptr<kirino::dvr::Lease> blocker;
    if (failure == 3)
      blocker = a.handle->budget->reserve(l.max_total_bytes - a.handle->budget->used() - 1);
    const size_t sizes[] = {sizeof(KirinoDVRPreparedEntry), sizeof(KirinoDVRSnapshot),
                            sizeof(KirinoDVRReader)};
    if (failure >= 4)
      allocation_failure::arm(
          sizes[failure - 4],
          failure == 6 && sizeof(KirinoDVRReader) == sizeof(KirinoDVRSnapshot) ? 1 : 0);
    auto used = a.handle->budget->used();
    auto id = a.handle->id;
    KirinoDVRPreparedEntry *entry = nullptr;
    KirinoDVRFailureDetail detail{};
    auto status = kirino_dvr_entry_prepare(a.handle, &pos, &entry, &detail);
    CHECK_EQ(status, failure >= 4 ? KIRINO_NO_MEMORY : KIRINO_LIMIT);
    CHECK(!entry);
    rolling(a.handle, id, used);
    CHECK_EQ(allocation_failure::next_size.load(), 0u);
    if (failure == 6)
      CHECK_EQ(allocation_failure::match_count.load(),
               sizeof(KirinoDVRReader) == sizeof(KirinoDVRSnapshot) ? 2u : 1u);
  }
}

void test_entry_allows_append_between_prepare_and_commit_and_owns_results() {
  Archive a;
  auto pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
  CHECK(entry);
  auto view = *kirino_dvr_entry_view(entry);
  auto source = kirino_dvr_reader_source(view.reader);
  uint8_t bytes[188];
  CHECK_EQ(source.read(source.context, bytes, sizeof(bytes)).status, KIRINO_AGAIN);
  KirinoDVRPreparedEntry *second = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &second, nullptr), KIRINO_INVALID_DATA);
  a.input.headers();
  a.input.pcr(600000);
  a.input.pes(600000, mpeg2());
  a.feed();
  KirinoDVREntryResult result{};
  CHECK_EQ(kirino_dvr_entry_commit(entry, &result, nullptr), KIRINO_OK);
  CHECK_EQ(result.reader, view.reader);
  CHECK_EQ(result.snapshot, view.snapshot);
  CHECK(!kirino_dvr_entry_view(entry));
  KirinoDVREntryResult again{};
  CHECK_EQ(kirino_dvr_entry_commit(entry, &again, nullptr), KIRINO_INVALID_DATA);
  kirino_dvr_entry_release(entry);
  CHECK_EQ(source.read(source.context, bytes, sizeof(bytes)).status, KIRINO_OK);
  CHECK_GT(kirino_dvr_snapshot_view(result.snapshot)->range_count, 0u);
  kirino_dvr_reader_release(result.reader);
  kirino_dvr_snapshot_release(result.snapshot);
  CHECK_EQ(a.handle->reader_count, 0u);
}

void test_entry_abort_is_idempotent_and_zero_future_seals_only_on_commit() {
  auto l = write_limits();
  l.max_future_bytes = 0;
  Archive a(l);
  auto pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  auto used = a.handle->budget->used();
  auto id = a.handle->id;
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
  auto reader = kirino_dvr_entry_view(entry)->reader;
  kirino_dvr_reader_retain(reader);
  kirino_dvr_entry_abort(entry);
  kirino_dvr_entry_abort(entry);
  kirino_dvr_entry_release(entry);
  uint8_t bytes[188];
  auto source = kirino_dvr_reader_source(reader);
  CHECK_EQ(source.read(source.context, bytes, 188).status, KIRINO_CANCELLED);
  kirino_dvr_reader_release(reader);
  rolling(a.handle, id, used);
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
  CHECK_EQ(a.handle->window.state, KIRINO_DVR_ROLLING);
  KirinoDVREntryResult result{};
  CHECK_EQ(kirino_dvr_entry_commit(entry, &result, nullptr), KIRINO_OK);
  CHECK_EQ(a.handle->window.state, KIRINO_DVR_SEALED);
  kirino_dvr_entry_release(entry);
  kirino_dvr_reader_release(result.reader);
  kirino_dvr_snapshot_release(result.snapshot);
}

void test_entry_suspend_finish_cancel_invalidates_ticket() {
  for (unsigned action = 0; action < 4; ++action) {
    Archive a;
    auto pos = a.range.begin;
    KirinoDVRPreparedEntry *entry = nullptr;
    CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
    if (action == 0) {
      auto rev = kirino_dvr_entry_suspend(a.handle);
      CHECK_EQ(kirino_dvr_entry_restore_admission(a.handle, rev), KIRINO_OK);
    }
    if (action == 1)
      CHECK_EQ(kirino_dvr_finish(a.handle, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
    if (action == 2)
      kirino_dvr_cancel(a.handle);
    if (action == 3)
      CHECK_EQ(kirino_dvr_clear(a.handle, true, nullptr), KIRINO_OK);
    KirinoDVREntryResult result{};
    CHECK_EQ(kirino_dvr_entry_commit(entry, &result, nullptr), KIRINO_SOURCE_CHANGED);
    CHECK(!result.reader);
    kirino_dvr_entry_release(entry);
    CHECK_EQ(a.handle->window.state, KIRINO_DVR_ROLLING);
    if (action == 1 || action == 2)
      CHECK_EQ(kirino_dvr_resume_rolling(a.handle, nullptr), KIRINO_END);
  }
}

void test_entry_rejects_evicted_preparation_without_mutation() {
  auto l = write_limits();
  l.max_past_bytes = 188 * 32;
  l.max_future_bytes = 188 * 32;
  Archive a(l);
  auto pos = a.range.begin;
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
  for (uint64_t n = 0; n < 100; ++n) {
    a.input.headers();
    a.input.pcr(600000 + n * 90000);
    a.input.pes(600000 + n * 90000, mpeg2());
  }
  a.feed();
  KirinoDVREntryResult result{};
  KirinoDVRFailureDetail detail{};
  CHECK_EQ(kirino_dvr_entry_commit(entry, &result, &detail), KIRINO_SOURCE_CHANGED);
  CHECK(detail.has_reason);
  CHECK_EQ(a.handle->window.state, KIRINO_DVR_ROLLING);
  kirino_dvr_entry_release(entry);
}

void test_entry_preserves_observed_timeline_boundary_and_rejects_new_boundary() {
  for (bool existing : {false, true}) {
    Archive a;
    auto pos = a.range.begin;
    if (existing)
      a.handle->gap(a.handle->received_end);
    KirinoDVRPreparedEntry *entry = nullptr;
    CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
    if (!existing)
      a.handle->gap(a.handle->received_end);
    KirinoDVREntryResult result{};
    CHECK_EQ(kirino_dvr_entry_commit(entry, &result, nullptr),
             existing ? KIRINO_OK : KIRINO_SOURCE_CHANGED);
    kirino_dvr_entry_release(entry);
    kirino_dvr_reader_release(result.reader);
    kirino_dvr_snapshot_release(result.snapshot);
  }
}

void test_entry_reclaims_history_outside_fixed_window_before_catch_up() {
  auto l = write_limits();
  l.max_past_bytes = 188 * 16;
  l.max_future_bytes = 188 * 32;
  l.max_index_entries = 8;
  Archive a(l);
  for (uint64_t n = 5; n < 8; ++n) {
    a.input.headers();
    a.input.pcr(90000 + n * 90000);
    a.input.pes(90000 + n * 90000, mpeg2());
  }
  a.feed();
  KirinoDVRSnapshot *held = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &held, nullptr), KIRINO_OK);
  const auto old_begin = kirino_dvr_snapshot_view(held)->ranges[0].begin;
  const auto position = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &position, &entry, nullptr), KIRINO_OK);
  const auto prepared_clock = kirino_dvr_entry_view(entry)->clock;
  static size_t commit_allocations = 0;
  commit_allocations = 0;
  allocation_failure::on_allocate = [](void *, size_t) { ++commit_allocations; };
  KirinoDVREntryResult result{};
  const auto committed = kirino_dvr_entry_commit(entry, &result, nullptr);
  allocation_failure::on_allocate = nullptr;
  CHECK_EQ(committed, KIRINO_OK);
  CHECK_EQ(commit_allocations, 0u);
  kirino_dvr_entry_release(entry);
  CHECK_EQ(result.window.begin_offset, 188u * 16);
  CHECK_EQ(result.window.state, KIRINO_DVR_ACTIVE);
  for (uint64_t n = 8; n < 10; ++n) {
    a.input.headers();
    a.input.pcr(90000 + n * 90000);
    a.input.pes(90000 + n * 90000, mpeg2());
  }
  a.feed();
  KirinoDVRStatus status{};
  CHECK_EQ(kirino_dvr_status(a.handle, &status), KIRINO_OK);
  CHECK_EQ(status.window.state, KIRINO_DVR_ACTIVE);
  CHECK_EQ(status.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(status.window.accepted_end, 188u * 40);
  CHECK_EQ(status.window.limit_offset, 188u * 64);
  CHECK_EQ(kirino_dvr_snapshot_view(held)->ranges[0].begin.ts.pes_offset, old_begin.ts.pes_offset);
  CHECK_EQ(result.clock.bootstrap_begin, prepared_clock.bootstrap_begin);
  CHECK_EQ(result.clock.expanded_pcr90k, prepared_clock.expanded_pcr90k);
  auto source = kirino_dvr_reader_source(result.reader);
  uint8_t bytes[188];
  const auto read = source.read(source.context, bytes, sizeof(bytes));
  CHECK_EQ(read.status, KIRINO_OK);
  CHECK_EQ(read.physical_offset, result.clock.bootstrap_begin);
  CHECK(std::equal(bytes, bytes + sizeof(bytes),
                   a.input.bytes.begin() + result.clock.bootstrap_begin));
  KirinoDVRPlaybackSelection selection{position, true, false, 0x101, 0};
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_complete_catch_up(a.handle, &selection, {900000, 90000, 0, true},
                                        {0, 90000, 0, true}, &edge, nullptr),
           KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
  CHECK(edge.completed);
  CHECK_EQ(edge.edge.ts.pts90k, 900000);
  CHECK_EQ(a.handle->window.state, KIRINO_DVR_ROLLING);
  kirino_dvr_reader_release(result.reader);
  kirino_dvr_snapshot_release(result.snapshot);
  kirino_dvr_snapshot_release(held);
}

void test_entry_abort_and_failed_commit_preserve_older_rolling_positions() {
  for (bool fail_commit : {false, true}) {
    auto l = write_limits();
    l.max_past_bytes = 188 * 16;
    l.max_future_bytes = 188 * 16;
    l.max_index_entries = 8;
    Archive a(l);
    for (uint64_t n = 5; n < 8; ++n) {
      a.input.headers();
      a.input.pcr(90000 + n * 90000);
      a.input.pes(90000 + n * 90000, mpeg2());
    }
    a.feed();
    const auto oldest = a.handle->ts_index()->position(a.handle->ts_index()->points().front()),
               latest = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
    KirinoDVRPreparedEntry *entry = nullptr;
    CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &latest, &entry, nullptr), KIRINO_OK);
    if (fail_commit) {
      a.handle->gap(a.handle->received_end);
      KirinoDVREntryResult result{};
      KirinoDVRFailureDetail detail{};
      CHECK_EQ(kirino_dvr_entry_commit(entry, &result, &detail), KIRINO_SOURCE_CHANGED);
      CHECK(detail.has_reason);
      CHECK_EQ(detail.reason, KIRINO_DVR_TIMELINE_BOUNDARY);
    }
    kirino_dvr_entry_abort(entry);
    kirino_dvr_entry_release(entry);
    CHECK_EQ(a.handle->window.state, KIRINO_DVR_ROLLING);
    CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &oldest, &entry, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_entry_view(entry)->access_point.ts.pes_offset, oldest.ts.pes_offset);
    kirino_dvr_entry_release(entry);
  }
}

void test_entry_discards_completed_pes_that_started_before_fixed_window() {
  auto l = write_limits();
  l.max_past_bytes = 188 * 16;
  l.max_future_bytes = 188 * 32;
  l.max_index_entries = 8;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  Stream input;
  input.add(0, si_test::pat());
  input.add(0x100,
            si_test::section(2, 100, 0, 0, 0,
                             {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  input.pcr(90000);
  const auto old_audio = input.pes(90000, pce_adts(), 0x102, true);
  auto video_headers = [&] {
    input.add(0, si_test::pat());
    input.add(0x100,
              si_test::section(2, 100, 0, 0, 0,
                               {0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0}));
  };
  for (uint64_t n = 0; n < 8; ++n) {
    video_headers();
    input.pcr(90000 + n * 9000);
    input.pes(90000 + n * 9000, mpeg2());
  }
  size_t fed = input.bytes.size();
  CHECK_EQ(kirino_dvr_feed(d, input.bytes.data(), fed, 0, nullptr), KIRINO_OK);
  const auto position = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(d, &position, &entry, nullptr), KIRINO_OK);
  CHECK_GT(kirino_dvr_entry_view(entry)->prepared_window.begin_offset, old_audio);
  KirinoDVREntryResult result{};
  CHECK_EQ(kirino_dvr_entry_commit(entry, &result, nullptr), KIRINO_OK);
  kirino_dvr_entry_release(entry);
  for (uint64_t n = 8; n < 12; ++n) {
    video_headers();
    input.pcr(90000 + n * 9000);
    input.pes(90000 + n * 9000, mpeg2());
  }
  input.pes(198000, pce_adts(), 0x102, true);
  CHECK_EQ(kirino_dvr_feed(d, input.bytes.data() + fed, input.bytes.size() - fed, fed, nullptr),
           KIRINO_OK);
  KirinoDVRStatus status{};
  CHECK_EQ(kirino_dvr_status(d, &status), KIRINO_OK);
  CHECK_EQ(status.window.state, KIRINO_DVR_ACTIVE);
  CHECK_EQ(status.reason, KIRINO_DVR_AVAILABLE);
  KirinoDVRPlaybackSelection selection{position, true, false, 0x101, 0};
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &edge, nullptr), KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(edge.edge.ts.pts90k, 189000);
  kirino_dvr_reader_release(result.reader);
  kirino_dvr_snapshot_release(result.snapshot);
  kirino_dvr_release(d);
}

int main() {
  try {
    test_entry_all_admission_failures_leave_window_rolling();
    test_entry_allows_append_between_prepare_and_commit_and_owns_results();
    test_entry_abort_is_idempotent_and_zero_future_seals_only_on_commit();
    test_entry_suspend_finish_cancel_invalidates_ticket();
    test_entry_rejects_evicted_preparation_without_mutation();
    test_entry_preserves_observed_timeline_boundary_and_rejects_new_boundary();
    test_entry_reclaims_history_outside_fixed_window_before_catch_up();
    test_entry_abort_and_failed_commit_preserve_older_rolling_positions();
    test_entry_discards_completed_pes_that_started_before_fixed_window();
    std::cout << "dvr_entry: 9 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
