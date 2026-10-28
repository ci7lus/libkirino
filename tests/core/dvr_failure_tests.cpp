// SPDX-License-Identifier: MPL-2.0
#include "dvr_writer_fixture.hpp"
#include "failing_new.hpp"
#include <iostream>
using namespace dvr_test;

void test_history_allocation_failure_preserves_no_memory_and_recording() {
  Archive a;
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  for (unsigned n = 0; n < 100; ++n)
    a.input.add(0x1fff, {});
  allocation_failure::next_size = 188 * 64;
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
  allocation_failure::next_size = sizeof(KirinoDVRSnapshot);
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

int main() {
  try {
    test_history_allocation_failure_preserves_no_memory_and_recording();
    test_history_gap_quota_failure_preserves_resource_detail();
    test_snapshot_system_failure_is_not_a_quota_failure();
    std::cout << "dvr_failure: 3 passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
