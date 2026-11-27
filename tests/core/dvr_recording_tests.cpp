// SPDX-License-Identifier: MPL-2.0
#include "dvr/recording_job.hpp"
#include "dvr_writer_fixture.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <thread>
using namespace dvr_test;

void test_history_live_handoff_has_no_duplicate_or_missing_packet() {
  Directory dir;
  Archive a;
  auto begin = a.range.begin;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_POSITION, begin};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  for (unsigned n = 0; n < 10; ++n)
    a.input.add(0x1fff, {});
  a.feed();
  auto expected = a.input.bytes;
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  a.input.add(0x1fff, {});
  a.feed();
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_FINISHED);
  CHECK_EQ(read_file(dir.file()), expected);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_zero_history_can_record_live_edge() {
  Directory dir;
  auto l = write_limits();
  l.max_past_bytes = 0;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto data = transport(188, 12);
  CHECK_EQ(kirino_dvr_feed(d, data.data(), data.size(), 0, nullptr), KIRINO_OK);
  CHECK(!d->store);
  CHECK(!d->index);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), data);
  CHECK(kirino_ts_write_result_view(result)->live_edge);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_dvr_release(d);
}

void test_future_limit_seals_history_but_keeps_recording() {
  Directory dir;
  auto l = write_limits();
  l.max_past_bytes = 188 * 32;
  l.max_future_bytes = 188 * 4;
  Archive a(l);
  auto pos = a.range.end;
  pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(a.handle, &pos, &window, nullptr), KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  for (unsigned n = 0; n < 12; ++n)
    a.input.add(0x1fff, {});
  a.feed();
  CHECK_EQ(a.handle->window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(a.handle->store->end(), 24u * 188);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_full_queue_fails_only_recording() {
  Directory dir;
  auto l = write_limits();
  l.max_writer_queue_bytes = 188 * 2;
  Archive a(l);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  for (unsigned n = 0; n < 10; ++n)
    a.input.add(0x1fff, {});
  a.feed();
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_QUEUE_LIMIT);
  CHECK_EQ(kirino_ts_write_result_view(result)->complete_packet_bytes, 188u * 2);
  CHECK(!a.handle->finished);
  CHECK_EQ(a.handle->received_end, a.input.bytes.size());
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_input_end_and_partial_tail() {
  for (auto reason : {KIRINO_DVR_INPUT_ENDED, KIRINO_DVR_INPUT_FAILED}) {
    Directory dir;
    Archive a;
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
             KIRINO_OK);
    auto at = a.input.bytes.size();
    for (unsigned n = 0; n < 5; ++n)
      a.input.add(0x1fff, {});
    a.input.bytes.insert(a.input.bytes.end(), 187, 0x55);
    a.feed();
    CHECK_EQ(kirino_dvr_finish(a.handle, reason, nullptr), KIRINO_OK);
    auto result = drain(job);
    auto v = kirino_ts_write_result_view(result);
    CHECK_EQ(v->end,
             reason == KIRINO_DVR_INPUT_ENDED ? KIRINO_TS_INPUT_ENDED : KIRINO_TS_INPUT_FAILED);
    CHECK_EQ(v->complete_packet_bytes, 188u * 5);
    CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + at, a.input.bytes.end() - 187));
    kirino_ts_write_job_release(job);
    kirino_ts_write_result_release(result);
  }
}

void test_finish_tail_does_not_wait_for_file_io() {
  Directory dir;
  Archive a;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;

  struct Gate {
    std::promise<void> entered, release;
    std::shared_future<void> wait;
  } gate;

  gate.wait = gate.release.get_future().share();
  auto ops = kirino::dvr::FileOps::system();
  ops.context = &gate;
  ops.write = [](void *c, int fd, const void *p, size_t n) -> ssize_t {
    auto &g = *static_cast<Gate *>(c);
    g.entered.set_value();
    g.wait.wait();
    return ::write(fd, p, n);
  };
  CHECK_EQ(
      kirino::dvr::record_create(a.handle, &start, dir.file().c_str(), nullptr, ops, &job, nullptr),
      KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  a.input.add(0x1fff, {});
  a.feed();
  auto worker =
      std::async(std::launch::async, [&] { return kirino_ts_write_job_step(job, nullptr); });
  gate.entered.get_future().wait();
  auto finish =
      std::async(std::launch::async, [&] { return kirino_ts_write_job_finish(job, nullptr); });
  bool ready = finish.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  gate.release.set_value();
  worker.get();
  CHECK_EQ(finish.get(), KIRINO_OK);
  CHECK(ready);
  a.input.add(0x1fff, {});
  a.feed();
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()),
           Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.begin() + cutoff + 188));
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_recording_queue_wraps_without_duplicate_ack() {
  Directory dir;
  auto l = write_limits();
  l.max_writer_queue_bytes = 188 * 4;
  Archive a(l);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  for (unsigned n = 0; n < 40; ++n) {
    a.input.add(0x1fff, {});
    a.feed();
    CHECK_EQ(kirino_ts_write_job_step(job, nullptr), KIRINO_OK);
  }
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  CHECK_EQ(kirino_ts_write_result_view(result)->unsaved_accepted_bytes, 0u);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_finishing_after_an_empty_read_keeps_the_last_packet() {
  Directory dir;
  Archive archive;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(
      kirino_dvr_record_create(archive.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
      KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_step(job, nullptr), KIRINO_AGAIN);
  auto ingress = job->control->recording;
  const auto empty = ingress->peek();
  const auto cutoff = archive.input.bytes.size();
  archive.input.add(0x1fff, {});
  archive.feed();
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);

  CHECK(empty.bytes.empty());
  CHECK(!empty.end);
  const auto last = ingress->peek();
  CHECK_EQ(last.bytes.size(), 188u);
  CHECK(last.end == KIRINO_TS_FINISHED);
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_FINISHED);
  CHECK_EQ(kirino_ts_write_result_view(result)->unsaved_accepted_bytes, 0u);
  CHECK_EQ(read_file(dir.file()),
           Bytes(archive.input.bytes.begin() + cutoff, archive.input.bytes.end()));
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_index_limit_stops_only_history_not_recording() {
  Directory dir;
  auto l = write_limits();
  l.max_index_entries = 8;
  Archive a(l);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto pos = a.handle->ts_index()->position(a.handle->ts_index()->points().back());
  KirinoDVRWindowResult window{};
  CHECK_EQ(dvr_test::enter_window(a.handle, &pos, &window, nullptr), KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  for (unsigned n = 0; n < 10; ++n) {
    a.input.headers();
    a.input.pcr(600000 + n * 90000);
    a.input.pes(600000 + n * 90000, mpeg2());
  }
  a.feed();
  CHECK_EQ(a.handle->window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(a.handle->window.reason, KIRINO_DVR_LIMIT);
  CHECK(!a.handle->finished);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_history_recording_reports_separate_transport_epochs() {
  Directory dir;
  Archive a;
  a.input.pcr(600000, 0, true);
  a.input.headers();
  a.input.pcr(690000);
  a.input.pes(690000, mpeg2());
  a.feed();
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_POSITION, a.range.begin};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  auto v = kirino_ts_write_result_view(result);
  CHECK_EQ(v->saved_range_count, 2u);
  CHECK_EQ(v->saved_ranges[0].end_offset, 20u * 188);
  CHECK_EQ(v->saved_ranges[1].begin_offset, 20u * 188);
  CHECK(!v->has_actual_range);
  CHECK_EQ(read_file(dir.file()), a.input.bytes);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_disabled_history_recordings_have_distinct_acquisitions() {
  Directory one, two;
  auto l = write_limits();
  l.max_past_bytes = 0;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  uint64_t last = 0, raw_offset = 0;
  for (const auto &path : {one.file(), two.file()}) {
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(kirino_dvr_record_create(d, &start, path.c_str(), nullptr, &job, nullptr), KIRINO_OK);
    auto bytes = transport(188, 4);
    CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw_offset, nullptr), KIRINO_OK);
    raw_offset += bytes.size();
    CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
    auto result = drain(job);
    auto observation = kirino_ts_write_result_view(result)->source_observation;
    CHECK_GT(observation.acquisition_epoch, last);
    last = observation.acquisition_epoch;
    CHECK_EQ(observation.source.value, kirino_source_identity_id(d->identity).value);
    kirino_ts_write_job_release(job);
    kirino_ts_write_result_release(result);
    CHECK(d->framer == nullptr);
  }
  kirino_dvr_release(d);
}

void test_finish_and_cancel_are_independent() {
  Directory one, two;
  Archive a;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *first = nullptr, *second = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, one.file().c_str(), nullptr, &first, nullptr),
           KIRINO_OK);
  CHECK_EQ(
      kirino_dvr_record_create(a.handle, &start, two.file().c_str(), nullptr, &second, nullptr),
      KIRINO_OK);
  auto cutoff = a.input.bytes.size();
  a.input.add(0x1fff, {});
  a.feed();
  kirino_ts_write_job_cancel(first);
  auto cancelled = drain(first);
  a.input.add(0x1fff, {});
  a.feed();
  CHECK_EQ(kirino_ts_write_job_finish(second, nullptr), KIRINO_OK);
  auto saved = drain(second);
  CHECK_EQ(kirino_ts_write_result_view(cancelled)->end, KIRINO_TS_CANCELLED);
  CHECK_EQ(kirino_ts_write_result_view(saved)->bootstrap_reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  CHECK_EQ(read_file(two.file()), Bytes(a.input.bytes.begin() + cutoff, a.input.bytes.end()));
  CHECK(!a.handle->finished);
  kirino_ts_write_job_release(first);
  kirino_ts_write_job_release(second);
  kirino_ts_write_result_release(cancelled);
  kirino_ts_write_result_release(saved);
}

void test_waiting_writer_flushes_sparse_input_and_wakes_on_shutdown() {
  enum class Stop { finish, cancel_job, cancel_archive, input_end, input_failure };
  for (auto stop : {Stop::finish, Stop::cancel_job, Stop::cancel_archive, Stop::input_end,
                    Stop::input_failure}) {
    Directory dir;
    Archive archive;
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(kirino_dvr_record_create(archive.handle, &start, dir.file().c_str(), nullptr, &job,
                                      nullptr),
             KIRINO_OK);
    const auto cutoff = archive.input.bytes.size();
    auto writer =
        std::async(std::launch::async, [&] { return kirino_ts_write_job_run(job, nullptr); });
    archive.input.add(0x1fff, {});
    archive.feed();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::error_code error;
    while (std::filesystem::file_size(dir.file(), error) != 188 &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool written_while_open = std::filesystem::file_size(dir.file(), error) == 188;
    KirinoTSWriteEnd reason = KIRINO_TS_FINISHED;
    switch (stop) {
    case Stop::finish:
      CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
      break;
    case Stop::cancel_job:
      reason = KIRINO_TS_CANCELLED;
      kirino_ts_write_job_cancel(job);
      break;
    case Stop::cancel_archive:
      reason = KIRINO_TS_CANCELLED;
      kirino_dvr_cancel(archive.handle);
      break;
    case Stop::input_end:
      reason = KIRINO_TS_INPUT_ENDED;
      CHECK_EQ(kirino_dvr_finish(archive.handle, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
      break;
    case Stop::input_failure:
      reason = KIRINO_TS_INPUT_FAILED;
      CHECK_EQ(kirino_dvr_finish(archive.handle, KIRINO_DVR_INPUT_FAILED, nullptr), KIRINO_OK);
      break;
    }
    CHECK_EQ(writer.get(), KIRINO_END);
    CHECK(written_while_open);
    auto result = drain(job);
    CHECK_EQ(kirino_ts_write_result_view(result)->end, reason);
    CHECK_EQ(read_file(dir.file()),
             Bytes(archive.input.bytes.begin() + cutoff, archive.input.bytes.end()));
    kirino_ts_write_result_release(result);
    kirino_ts_write_job_release(job);
  }
}

int main() {
  try {
    test_waiting_writer_flushes_sparse_input_and_wakes_on_shutdown();
    test_finishing_after_an_empty_read_keeps_the_last_packet();
    test_history_live_handoff_has_no_duplicate_or_missing_packet();
    test_zero_history_can_record_live_edge();
    test_future_limit_seals_history_but_keeps_recording();
    test_full_queue_fails_only_recording();
    test_input_end_and_partial_tail();
    test_finish_tail_does_not_wait_for_file_io();
    test_recording_queue_wraps_without_duplicate_ack();
    test_index_limit_stops_only_history_not_recording();
    test_history_recording_reports_separate_transport_epochs();
    test_disabled_history_recordings_have_distinct_acquisitions();
    test_finish_and_cancel_are_independent();
    std::cout << "dvr_recording: 13 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
