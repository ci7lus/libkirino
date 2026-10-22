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
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d), KIRINO_OK);
    CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4), KIRINO_OK);
    Stream stream;
    for (unsigned n = 0; n < 5; ++n) {
      stream.headers();
      stream.pcr(90000 + n * 90000);
      stream.pes(90000 + n * 90000, mpeg2());
    }
    auto bytes = clock_test::wrap(stream.bytes, stride);
    CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 912), KIRINO_OK);
    auto p = d->index->points().back();
    KirinoDVRSourcePosition proof{
        3,        4, {{901}, 1}, 100, 912 + p.pes_offset / 188 * stride + (stride == 192 ? 4 : 0),
        p.raw_pts};
    KirinoDVRPositionResult result{};
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &result), KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(result.position.pes_offset, p.pes_offset);
    ++proof.connection_revision;
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &result), KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_STALE_IDENTITY);
    --proof.connection_revision;
    ++proof.raw_pts90k;
    CHECK_EQ(kirino_dvr_resolve_source_position(d, &proof, &result), KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_POSITION_UNAVAILABLE);
    kirino_dvr_release(d);
  }
}

void test_clear_invalidates_readers_but_preserves_export_pins() {
  Archive a;
  Directory dir;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &reader), KIRINO_OK);
  CHECK(reader.reader);
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job),
           KIRINO_OK);
  auto old_id = a.handle->id;
  CHECK_EQ(kirino_dvr_clear(a.handle, false), KIRINO_OK);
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
  CHECK_EQ(kirino_dvr_bind_source(a.handle, {901}, 3, 4), KIRINO_INVALID_DATA);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job),
           KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  auto observation = a.handle->normalization_observation;
  auto pos = a.handle->index->points().back().position;
  KirinoDVRWindowResult window{};
  CHECK_EQ(kirino_dvr_enter(a.handle, &pos, &window), KIRINO_OK);
  CHECK_EQ(window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(kirino_dvr_clear(a.handle, true), KIRINO_OK);
  CHECK_EQ(a.handle->normalization_observation.acquisition_epoch, observation.acquisition_epoch);
  a.input.headers();
  a.input.pcr(600000);
  a.input.pes(600000, mpeg2());
  a.feed();
  CHECK_EQ(a.handle->store->begin(), cutoff);
  CHECK_EQ(kirino_ts_write_job_finish(job), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_failed_clear_does_not_break_export_or_generation() {
  Archive a;
  Directory dir;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job),
           KIRINO_OK);
  auto credit = a.handle->budget->reserve(size_t(a.handle->limits.max_total_bytes) -
                                          a.handle->budget->used() - 512 * 1024);
  auto id = a.handle->id;
  CHECK_EQ(kirino_dvr_clear(a.handle, false), KIRINO_LIMIT);
  CHECK_EQ(a.handle->id, id);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), a.input.bytes);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void test_reader_interrupt_at_tail_is_independent_of_cancel() {
  Archive a;
  KirinoDVRReaderResult result{};
  CHECK_EQ(kirino_dvr_reader_create(a.handle, &a.range.begin, &result), KIRINO_OK);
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

int main() {
  try {
    test_presented_source_position_requires_exact_scope_and_pes();
    test_clear_invalidates_readers_but_preserves_export_pins();
    test_clear_keeps_recording_cutoff_and_raw_reception();
    test_failed_clear_does_not_break_export_or_generation();
    test_reader_interrupt_at_tail_is_independent_of_cancel();
    std::cout << "dvr_scope: 5 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
