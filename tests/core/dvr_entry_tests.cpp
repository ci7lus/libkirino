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
    auto pos = a.handle->ts_index()->points().back().position;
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
  auto pos = a.handle->ts_index()->points().back().position;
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
  auto pos = a.handle->ts_index()->points().back().position;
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
  for (unsigned n = 0; n < 100; ++n) {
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

int main() {
  try {
    test_entry_all_admission_failures_leave_window_rolling();
    test_entry_allows_append_between_prepare_and_commit_and_owns_results();
    test_entry_abort_is_idempotent_and_zero_future_seals_only_on_commit();
    test_entry_suspend_finish_cancel_invalidates_ticket();
    test_entry_rejects_evicted_preparation_without_mutation();
    test_entry_preserves_observed_timeline_boundary_and_rejects_new_boundary();
    std::cout << "dvr_entry: 6 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
