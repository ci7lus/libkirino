// SPDX-License-Identifier: MPL-2.0
#include "dvr/entry.hpp"
#include "dvr_writer_fixture.hpp"
#include "failing_new.hpp"
#include <iostream>
using namespace dvr_test;

void test_restart_keeps_snapshot_export_and_invalidates_positions() {
  Archive a;
  Directory dir;
  KirinoDVRSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, nullptr), KIRINO_OK);
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  const auto saved_range = kirino_dvr_snapshot_view(snapshot)->ranges[0];
  const auto observation = job->result->view.source_observation;
  auto before = a.handle->id;
  CHECK_EQ(kirino_dvr_finish(a.handle, KIRINO_DVR_INPUT_FAILED, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_OK);
  CHECK(a.handle->id != before);
  CHECK_EQ(a.handle->raw_source.value, 901u);
  CHECK_EQ(a.handle->reception_id, 3u);
  CHECK_EQ(kirino_dvr_snapshot_view(snapshot)->dvr_id, before);
  CHECK(!a.handle->finished);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_STALE_IDENTITY);
  CHECK(!reader.reader);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), a.input.bytes);
  const auto &view = *kirino_ts_write_result_view(result);
  CHECK(view.has_actual_range);
  CHECK_EQ(view.source_observation.source.value, observation.source.value);
  CHECK_EQ(view.source_observation.acquisition_epoch, observation.acquisition_epoch);
  for (const auto &range : {view.actual_range, kirino_dvr_snapshot_view(snapshot)->ranges[0]}) {
    CHECK_EQ(range.begin.dvr_id, saved_range.begin.dvr_id);
    CHECK_EQ(range.begin.source.value, saved_range.begin.source.value);
    CHECK_EQ(range.begin.service.source.value, saved_range.begin.service.source.value);
    CHECK_EQ(range.begin.service.value, saved_range.begin.service.value);
    CHECK_EQ(range.begin.timeline_epoch, saved_range.begin.timeline_epoch);
    CHECK_EQ(range.begin.index_revision, saved_range.begin.index_revision);
    CHECK_EQ(range.end.index_revision, saved_range.end.index_revision);
    CHECK_EQ(range.end.ts.pts90k, saved_range.end.ts.pts90k);
    CHECK_EQ(range.end.ts.pes_offset, saved_range.end.ts.pes_offset);
  }
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_snapshot_release(snapshot);
  a.input.headers();
  a.input.pcr(600000);
  a.input.pes(600000, mpeg2());
  a.feed();
  auto pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &pos, &entry, nullptr), KIRINO_OK);
  kirino_dvr_entry_release(entry);
}

void test_restart_refuses_readers_pending_entries_active_and_draining_recordings() {
  Archive a;
  Directory dir;
  auto id = a.handle->id;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  CHECK_EQ(a.handle->id, id);
  kirino_dvr_reader_release(reader.reader);
  KirinoDVRPreparedEntry *entry = nullptr;
  CHECK_EQ(kirino_dvr_entry_prepare(a.handle, &a.range.begin, &entry, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  kirino_dvr_entry_release(entry);
  KirinoTSWriteJob *job = nullptr;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  auto result = drain(job);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_OK);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_restart_allocation_failure_preserves_old_history() {
  for (auto size : {sizeof(kirino::dvr::BytePageRing), sizeof(kirino::dvr::TransportIndex)}) {
    Archive a;
    auto id = a.handle->id;
    auto used = a.handle->budget->used();
    auto end = a.handle->read_end();
    allocation_failure::arm(size);
    KirinoDVRFailureDetail detail{};
    CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, &detail), KIRINO_NO_MEMORY);
    CHECK_EQ(detail.stage, KIRINO_DVR_STAGE_RESTART);
    CHECK_EQ(a.handle->id, id);
    CHECK_EQ(a.handle->raw_source.value, 0u);
    CHECK_EQ(a.handle->read_end(), end);
    CHECK_EQ(a.handle->budget->used(), used);
  }
}

void test_past_zero_restart_never_allocates_history() {
  auto l = write_limits();
  l.max_past_bytes = 0;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(d, {901}, 3, 4, nullptr), KIRINO_OK);
  CHECK(!d->store);
  CHECK(!d->index);
  CHECK(!d->framer);
  CHECK_EQ(d->budget->used(), 0u);
  kirino_dvr_cancel(d);
  CHECK_EQ(kirino_dvr_restart_bound(d, {901}, 3, 4, nullptr), KIRINO_CANCELLED);
  kirino_dvr_release(d);
}

void test_restart_preserves_previous_history_end() {
  auto l = write_limits();
  l.max_future_bytes = 0;
  Archive a(l);
  KirinoDVRHistoryEnd sealed{};
  CHECK(!kirino_dvr_sealed_history_end(a.handle, &sealed));
  auto position = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRWindowResult window{};
  CHECK_EQ(enter_window(a.handle, &position, &window, nullptr), KIRINO_OK);
  auto previous = a.handle->last_history_end;
  CHECK(kirino_dvr_sealed_history_end(a.handle, &sealed));
  CHECK_EQ(sealed.dvr_id, previous.dvr_id);
  CHECK_EQ(sealed.event_revision, previous.event_revision);
  CHECK_EQ(sealed.offset, previous.offset);
  CHECK_EQ(sealed.kind, previous.kind);
  CHECK_EQ(previous.kind, KIRINO_DVR_HISTORY_FUTURE_LIMIT);
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_OK);
  CHECK_EQ(a.handle->last_history_end.dvr_id, previous.dvr_id);
  CHECK_EQ(a.handle->last_history_end.event_revision, previous.event_revision);
  CHECK(a.handle->id != previous.dvr_id);
  CHECK(!kirino_dvr_sealed_history_end(a.handle, &sealed));
}

void test_capture_resume_keeps_sealed_history_across_raw_gap() {
  auto l = write_limits();
  l.max_future_bytes = 0;
  Archive a(l);
  Directory dir;
  CHECK_EQ(kirino_dvr_restart_bound(a.handle, {901}, 3, 4, nullptr), KIRINO_OK);
  a.input.headers();
  a.input.pcr(600000);
  a.input.pes(600000, mpeg2());
  a.input.pcr(690000);
  a.input.pes(690000, mpeg2());
  a.feed();
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  KirinoDVRSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, nullptr), KIRINO_OK);
  auto view = kirino_dvr_snapshot_view(snapshot);
  CHECK_GT(view->range_count, 0u);
  auto position = view->ranges[0].begin;
  auto id = a.handle->id;
  KirinoDVRWindowResult window{};
  CHECK_EQ(enter_window(a.handle, &position, &window, nullptr), KIRINO_OK);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &position, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  auto end = a.handle->read_end();
  auto history_end = a.handle->last_history_end;
  auto used = a.handle->budget->used();
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {902}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {901}, 3, 4, nullptr), KIRINO_OK);
  CHECK_EQ(a.handle->budget->used(), used);
  CHECK_EQ(a.handle->id, id);
  CHECK_EQ(a.handle->read_end(), end);
  CHECK_EQ(a.handle->last_history_end.event_revision, history_end.event_revision);
  CHECK_EQ(kirino_dvr_snapshot_view(snapshot)->dvr_id, id);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  auto bytes = transport(188, 5);
  CHECK_EQ(kirino_dvr_feed(a.handle, bytes.data(), bytes.size(), a.fed + 4096, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), bytes);
  CHECK_EQ(a.handle->read_end(), end);
  CHECK_EQ(a.handle->id, id);
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {901}, 3, 4, nullptr), KIRINO_OK);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_reader_release(reader.reader);
  kirino_dvr_snapshot_release(snapshot);
  CHECK_EQ(kirino_dvr_finish(a.handle, KIRINO_DVR_INPUT_FAILED, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_resume_capture(a.handle, {901}, 3, 4, nullptr), KIRINO_END);
}

int main() {
  try {
    test_restart_keeps_snapshot_export_and_invalidates_positions();
    test_restart_refuses_readers_pending_entries_active_and_draining_recordings();
    test_restart_allocation_failure_preserves_old_history();
    test_past_zero_restart_never_allocates_history();
    test_restart_preserves_previous_history_end();
    test_capture_resume_keeps_sealed_history_across_raw_gap();
    std::cout << "dvr_restart: 6 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
