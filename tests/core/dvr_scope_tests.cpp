// SPDX-License-Identifier: MPL-2.0
#include "dvr_writer_fixture.hpp"
#include <chrono>
#include <future>
#include <iostream>
using namespace dvr_test;

void test_presented_source_position_requires_exact_scope_and_pes() {
  for (size_t stride : {188, 192, 204}) {
    auto limits = write_limits();
    KirinoDVR *d = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
    Stream stream;
    for (unsigned n = 0; n < 5; ++n) {
      stream.headers();
      stream.pcr(90000 + n * 90000);
      stream.pes(90000 + n * 90000, mpeg2());
    }
    auto bytes = clock_test::wrap(stream.bytes, stride);
    CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 912, nullptr), KIRINO_OK);
    auto p = d->ts_index()->points().back();
    KirinoDVRSourcePosition proof{
        3,        4, {{901}, 1}, 100, 912 + p.pes_offset / 188 * stride + (stride == 192 ? 4 : 0),
        p.raw_pts};
    KirinoDVRPositionResult result{};
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &result, nullptr), KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(result.position.ts.pes_offset, p.pes_offset);
    ++proof.connection_revision;
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &result, nullptr), KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_STALE_IDENTITY);
    --proof.connection_revision;
    ++proof.raw_pts90k;
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &result, nullptr), KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_POSITION_UNAVAILABLE);
    kirino_dvr_release(d);
  }
}

void test_clear_invalidates_readers_but_preserves_export_pins() {
  Archive a;
  Directory dir;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto old_id = a.handle->id;
  CHECK_EQ(kirino_dvr_clear(a.handle, false, nullptr), KIRINO_OK);
  CHECK(a.handle->id != old_id);
  CHECK_EQ(a.handle->store->begin(), a.handle->received_end);
  CHECK_EQ(a.handle->store->end(), a.handle->received_end);
  uint8_t bytes[188];
  auto source = kirino_dvr_reader_source(reader.reader);
  CHECK_EQ(source.read(source.context, bytes, 188).status, KIRINO_SOURCE_CHANGED);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), a.input.bytes);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_reader_release(reader.reader);
}

void test_clear_keeps_recording_cutoff_and_raw_reception() {
  auto limits = write_limits();
  limits.max_future_bytes = 0;
  Archive a(limits);
  Directory dir;
  CHECK_EQ(kirino_dvr_bind_source(a.handle, {901}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  auto observation = a.handle->normalization_observation;
  auto pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(a.handle, &pos, &window, nullptr), KIRINO_OK);
  CHECK_EQ(window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(kirino_dvr_clear(a.handle, true, nullptr), KIRINO_OK);
  CHECK_EQ(a.handle->normalization_observation.acquisition_epoch, observation.acquisition_epoch);
  a.input.headers();
  a.input.pcr(600000);
  a.input.pes(600000, mpeg2());
  a.feed();
  CHECK_EQ(a.handle->store->begin(), cutoff);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_failed_clear_does_not_break_export_or_generation() {
  Archive a;
  Directory dir;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto credit = a.handle->budget->reserve(size_t(a.handle->limits.max_total_bytes) -
                                          a.handle->budget->used() - 512 * 1024);
  auto id = a.handle->id;
  CHECK_EQ(kirino_dvr_clear(a.handle, false, nullptr), KIRINO_LIMIT);
  CHECK_EQ(a.handle->id, id);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), a.input.bytes);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_reader_interrupt_at_tail_is_independent_of_cancel() {
  Archive a;
  KirinoDVRReaderResult result{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &result, nullptr), KIRINO_OK);
  auto source = kirino_dvr_reader_source(result.reader);
  CHECK_EQ(source.seek(source.context, a.handle->read_end(), KIRINO_SEEK_SET).status, KIRINO_OK);
  std::promise<void> started;
  auto waiting = std::async(std::launch::async, [&] {
    uint8_t bytes[188];
    started.set_value();
    return source.read(source.context, bytes, 188);
  });
  started.get_future().wait();
  kirino_dvr_reader_interrupt(result.reader);
  CHECK_EQ(waiting.get().status, KIRINO_AGAIN);
  source.cancel(source.context);
  uint8_t bytes[188];
  CHECK_EQ(source.read(source.context, bytes, 188).status, KIRINO_CANCELLED);
  kirino_dvr_reader_release(result.reader);
}

void test_exact_presented_pes_resolves_when_its_rap_bootstrap_is_within_limit() {
  auto limits = write_limits();
  limits.max_bootstrap_bytes = 4 * 188;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
  Stream s;
  s.headers();
  s.pcr(90000);
  auto rap = s.pes(90000, mpeg2());
  for (unsigned n = 0; n < 8; ++n)
    s.add(0x1fff, {});
  auto target = s.pes(180000, Bytes{0, 0, 1, 0, 0, 0x17, 0xff, 0xf8});
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data(), s.bytes.size(), 0, nullptr), KIRINO_OK);
  KirinoDVRSourcePosition proof{3, 4, {{901}, 1}, 100, target, 180000};
  KirinoDVRPositionResult position{};
  CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &position, nullptr), KIRINO_OK);
  CHECK_EQ(position.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(position.position.ts.pes_offset, target);
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(d, &position.position, &window, nullptr), KIRINO_OK);
  CHECK_EQ(window.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(window.anchor.ts.pes_offset, target);
  CHECK_EQ(window.limit_offset, (target + 188) + limits.max_future_bytes);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(d, &position.position, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(reader.clock.bootstrap_end, rap + 188);
  kirino_dvr_reader_release(reader.reader);
  kirino_dvr_release(d);
}

void test_missing_bootstrap_resolves_receipt_but_rejects_playback() {
  auto limits = write_limits();
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
  Stream s;
  s.headers();
  s.pcr(90000);
  auto target = s.pes(90000, Bytes{0, 0, 1, 0, 0, 0x17, 0xff, 0xf8});
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data(), s.bytes.size(), 0, nullptr), KIRINO_OK);
  KirinoDVRSourcePosition proof{3, 4, {{901}, 1}, 100, target, 90000};
  KirinoDVRPositionResult position{};
  CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &position, nullptr), KIRINO_OK);
  CHECK_EQ(position.reason, KIRINO_DVR_AVAILABLE);
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(d, &position.position, &window, nullptr), KIRINO_OK);
  CHECK_EQ(window.reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(d, &position.position, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  CHECK_EQ(reader.reader, nullptr);
  CHECK(d->index->range_count() == 0);
  CHECK_EQ(d->index->playable_end(0, s.bytes.size()), 0u);
  Directory dir;
  KirinoDVRRange range{position.position, position.position};
  ++range.end.ts.pts90k;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(d, &range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_UNSUPPORTED);
  CHECK_EQ(job, nullptr);
  CHECK(!std::filesystem::exists(dir.file()));
  KirinoDVRPlaybackSelection selection{position.position, true, false, 0x101, 0};
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_live_edge(d, &selection, &edge, nullptr), KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  d->ts_index()->trim(target + 188);
  CHECK(d->ts_index()->points().empty());
  CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &position, nullptr), KIRINO_OK);
  CHECK_EQ(position.reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  kirino_dvr_release(d);
}

void test_bootstrap_eviction_does_not_erase_retained_pes_receipt() {
  Archive a;
  auto point = a.handle->ts_index()->points().back();
  a.handle->ts_index()->trim(point.pes_offset);
  CHECK(a.handle->ts_index()->find(a.handle->ts_index()->position(point)));
  CHECK(!a.handle->ts_index()->access_point(a.handle->ts_index()->position(point), point.pes_offset,
                                            a.handle->read_end()));
}

void test_receipt_only_entries_obey_index_quota() {
  for (bool protect : {false, true}) {
    auto limits = write_limits();
    limits.max_index_entries = 8;
    KirinoDVR *d = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
    d->index->protect_window(protect);
    Stream s;
    s.headers();
    s.pcr(90000);
    for (unsigned n = 0; n < 12; ++n)
      s.pes(90000 + n * 9000, Bytes{0, 0, 1, 0, 0, 0x17, 0xff, 0xf8});
    auto status = kirino_dvr_feed(d, s.bytes.data(), s.bytes.size(), 0, nullptr);
    CHECK_EQ(status, KIRINO_OK);
    CHECK_EQ(d->ts_index()->points().size(), 8u);
    KirinoDVRWindowResult window{};
    CHECK_EQ(kirino_dvr_window(d, &window), KIRINO_OK);
    if (protect) {
      CHECK_EQ(window.state, KIRINO_DVR_SEALED);
      CHECK_EQ(window.reason, KIRINO_DVR_LIMIT);
    } else
      CHECK_EQ(window.state, KIRINO_DVR_ROLLING);
    CHECK_LE(d->index->resident_bytes(), limits.max_index_bytes);
    kirino_dvr_release(d);
  }
}

void test_evicted_tables_do_not_erase_known_service_pes_receipt() {
  auto limits = write_limits();
  limits.max_past_bytes = 8 * 188;
  limits.max_future_bytes = 0;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
  Stream s;
  s.headers();
  s.pcr(90000);
  s.pes(90000, mpeg2());
  for (unsigned n = 0; n < 16; ++n)
    s.add(0x1fff, {});
  s.pcr(180000);
  auto target = s.pes(180000, mpeg2());
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data(), s.bytes.size(), 0, nullptr), KIRINO_OK);
  KirinoDVRSourcePosition proof{3, 4, {{901}, 1}, 100, target, 180000};
  KirinoDVRPositionResult position{};
  CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &position, nullptr), KIRINO_OK);
  CHECK_EQ(position.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(position.position.ts.pes_offset, target);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(d, &position.position, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  CHECK_EQ(reader.reader, nullptr);
  kirino_dvr_release(d);
}

void test_default_snapshot_quota_allows_retained_refresh_at_8192_points() {
  auto limits = write_limits();
  limits.max_total_bytes = 40 * 1024 * 1024;
  limits.max_past_bytes = 16 * 1024 * 1024;
  limits.max_future_bytes = 16 * 1024 * 1024;
  limits.max_index_bytes = 2 * 1024 * 1024;
  limits.max_index_entries = 8192;
  limits.max_bootstrap_bytes = 1024 * 1024;
  limits.max_snapshot_bytes = 2 * 1024 * 1024;
  KirinoDVR *raw = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)> d(raw, kirino_dvr_release);
  Stream stream;
  for (unsigned n = 0; n < 8192; ++n) {
    stream.headers();
    stream.pcr(90000 + n * 3000);
    stream.pes(90000 + n * 3000, mpeg2());
  }
  CHECK_EQ(kirino_dvr_feed(raw, stream.bytes.data(), stream.bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(raw->ts_index()->points().size(), 8192u);
  auto before = raw->budget->used();
  for (unsigned round = 0; round < 2; ++round) {
    KirinoDVRSnapshot *snapshots[3]{};
    for (auto &snapshot : snapshots) {
      CHECK_EQ(kirino_dvr_snapshot(raw, &snapshot, nullptr), KIRINO_OK);
      CHECK_EQ(kirino_dvr_snapshot_view(snapshot)->range_count, 1u);
    }
    CHECK_LE(raw->snapshots->used(), 4095u);
    for (auto snapshot : snapshots)
      kirino_dvr_snapshot_release(snapshot);
    CHECK_EQ(raw->budget->used(), before);
    CHECK_EQ(raw->snapshots->used(), 0u);
  }
}

void test_snapshot_quota_denial_releases_parent_lease() {
  Archive a;
  KirinoDVRSnapshot *old = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &old, nullptr), KIRINO_OK);
  auto old_view = *kirino_dvr_snapshot_view(old);
  auto before = a.handle->budget->used();
  auto snapshots = a.handle->snapshots;
  a.handle->snapshots = std::make_shared<kirino::dvr::Budget>(1);
  KirinoDVRSnapshot *failed = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &failed, nullptr), KIRINO_LIMIT);
  CHECK_EQ(failed, nullptr);
  CHECK_EQ(a.handle->budget->used(), before);
  a.handle->snapshots = snapshots;
  auto remaining = a.handle->limits.max_total_bytes - a.handle->budget->used();
  auto blocker = a.handle->budget->reserve(size_t(remaining) - 1);
  auto occupied = a.handle->budget->used();
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &failed, nullptr), KIRINO_LIMIT);
  CHECK_EQ(failed, nullptr);
  CHECK_EQ(a.handle->budget->used(), occupied);
  CHECK_EQ(kirino_dvr_snapshot_view(old)->ranges[0].begin.ts.pts90k,
           old_view.ranges[0].begin.ts.pts90k);
  blocker.reset();
  kirino_dvr_snapshot_release(old);
}

void test_snapshot_limit_reports_exact_resource() {
  Archive a;
  auto budget = a.handle->snapshots;
  a.handle->snapshots = std::make_shared<kirino::dvr::Budget>(1, KIRINO_DVR_RESOURCE_SNAPSHOT);
  KirinoDVRSnapshot *snapshot = nullptr;
  KirinoDVRFailureDetail detail{};
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, &detail), KIRINO_LIMIT);
  CHECK_EQ(detail.native_status, KIRINO_LIMIT);
  CHECK(detail.has_resource);
  CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_SNAPSHOT);
  CHECK_EQ(detail.resource.limit, 1u);
  CHECK_GT(detail.resource.requested, 1u);
  CHECK_EQ(detail.resource.used, 0u);
  KirinoDVRStatus state{};
  auto used = a.handle->budget->used();
  CHECK_EQ(kirino_dvr_status(a.handle, &state), KIRINO_OK);
  CHECK_EQ(state.dvr_id, a.handle->id);
  CHECK_EQ(a.handle->budget->used(), used);
  a.handle->snapshots = budget;
  auto blocker = a.handle->budget->reserve(size_t(a.handle->limits.max_total_bytes - used) - 1);
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &snapshot, &detail), KIRINO_LIMIT);
  CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_TOTAL);
}

int main() {
  try {
    test_snapshot_limit_reports_exact_resource();
    test_default_snapshot_quota_allows_retained_refresh_at_8192_points();
    test_snapshot_quota_denial_releases_parent_lease();
    test_presented_source_position_requires_exact_scope_and_pes();
    test_clear_invalidates_readers_but_preserves_export_pins();
    test_clear_keeps_recording_cutoff_and_raw_reception();
    test_failed_clear_does_not_break_export_or_generation();
    test_reader_interrupt_at_tail_is_independent_of_cancel();
    test_exact_presented_pes_resolves_when_its_rap_bootstrap_is_within_limit();
    test_missing_bootstrap_resolves_receipt_but_rejects_playback();
    test_bootstrap_eviction_does_not_erase_retained_pes_receipt();
    test_receipt_only_entries_obey_index_quota();
    test_evicted_tables_do_not_erase_known_service_pes_receipt();
    std::cout << "dvr_scope: 13 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
