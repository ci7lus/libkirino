// SPDX-License-Identifier: MPL-2.0
#include "dvr_writer_fixture.hpp"
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <future>
#include <iostream>
using namespace dvr_test;

void test_export_preserves_all_pid_packets_without_synthetic_prefix() {
  Directory dir;
  Archive a;
  KirinoTSWriteJob *job = nullptr;
  KirinoTSWriteOptions options{};
  CHECK_EQ(
      kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), &options, &job, nullptr),
      KIRINO_OK);
  CHECK(job);
  CHECK(!std::filesystem::exists(dir.file()));
  auto result = drain(job);
  auto view = kirino_ts_write_result_view(result);
  CHECK_EQ(view->end, KIRINO_TS_COMPLETED);
  CHECK_EQ(view->file_size, a.input.bytes.size());
  CHECK_EQ(view->complete_packet_bytes, view->file_size);
  CHECK(view->flush_completed);
  CHECK(view->close_completed);
  CHECK(!view->storage_sync_completed);
  CHECK(!view->partial_file);
  CHECK_EQ(read_file(dir.file()), a.input.bytes);
  kirino_ts_write_job_release(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->file_size, a.input.bytes.size());
  kirino_ts_write_result_release(result);
}

void test_export_admission_precedes_exclusive_create() {
  Directory dir;
  Archive a;
  KirinoTSWriteJob *job = nullptr;
  KirinoTSWriteOptions options{};
  auto wrong = a.range;
  ++wrong.end.timeline_epoch;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &wrong, dir.file().c_str(), &options, &job, nullptr),
           KIRINO_INVALID_DATA);
  CHECK(!job);
  CHECK(!std::filesystem::exists(dir.file()));
  {
    std::ofstream f(dir.file());
    f << "original";
  }
  auto original = read_file(dir.file());
  CHECK_EQ(
      kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), &options, &job, nullptr),
      KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_OPEN_FAILED);
  CHECK_EQ(read_file(dir.file()), original);
  CHECK(!kirino_ts_write_result_view(result)->destination_created);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_export_pin_survives_eviction_without_blocking_feed() {
  Directory dir;
  auto l = write_limits();
  l.max_past_bytes = 188 * 16;
  l.max_future_bytes = 188 * 16;
  Archive a(l);
  KirinoTSWriteJob *job = nullptr;
  KirinoTSWriteOptions options{};
  auto expected = a.input.bytes;
  CHECK_EQ(
      kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), &options, &job, nullptr),
      KIRINO_OK);
  for (unsigned n = 0; n < 100; ++n)
    a.input.add(0x1fff, {});
  a.feed();
  CHECK_GT(a.handle->store->begin(), 0u);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), expected);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_cancel_before_first_step_creates_no_file() {
  Directory dir;
  Archive a;
  KirinoTSWriteJob *job = nullptr;
  KirinoTSWriteOptions options{};
  CHECK_EQ(
      kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), &options, &job, nullptr),
      KIRINO_OK);
  kirino_ts_write_job_cancel(job);
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_CANCELLED);
  CHECK(!std::filesystem::exists(dir.file()));
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void test_completed_job_does_not_retain_entire_archive() {
  Directory dir;
  Archive a;
  KirinoTSWriteJob *job = nullptr;
  KirinoTSWriteOptions options{};
  auto budget = a.handle->budget;
  CHECK_EQ(
      kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), &options, &job, nullptr),
      KIRINO_OK);
  auto result = drain(job);
  kirino_dvr_release(a.handle);
  a.handle = nullptr;
  CHECK_LE(budget->used(), 65536u);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  CHECK_EQ(budget->used(), 0u);
}

struct Faults {
  int mode, writes = 0, opens = 0, flushes = 0, closes = 0, syncs = 0;

  kirino::dvr::FileOps ops() {
    return {this,
            [](void *c, const char *p, int flags, mode_t mode) {
              ++static_cast<Faults *>(c)->opens;
              return ::open(p, flags, mode);
            },
            [](void *c, int fd, const void *p, size_t n) -> ssize_t {
              auto &f = *static_cast<Faults *>(c);
              ++f.writes;
              CHECK_LE(n, 65424u);
              if (f.mode == 1) {
                if (f.writes == 1) {
                  errno = EINTR;
                  return -1;
                }
                if (f.writes == 3) {
                  errno = ENOSPC;
                  return -1;
                }
                n = std::min(n, size_t(100));
              }
              return ::write(fd, p, n);
            },
            [](void *c, FILE *file) {
              auto &f = *static_cast<Faults *>(c);
              ++f.flushes;
              auto r = std::fflush(file);
              if (f.mode == 2) {
                errno = EIO;
                return -1;
              }
              return r;
            },
            [](void *c, FILE *file) {
              auto &f = *static_cast<Faults *>(c);
              ++f.closes;
              auto r = std::fclose(file);
              if (f.mode == 3) {
                errno = EIO;
                return -1;
              }
              return r;
            },
            [](void *c, int fd) {
              auto &f = *static_cast<Faults *>(c);
              ++f.syncs;
              if (f.mode == 4) {
                errno = EIO;
                return -1;
              }
              return ::fsync(fd);
            }};
  }
};

void test_short_write_enospc_flush_close_and_cancel_results() {
  for (int mode = 1; mode <= 4; ++mode) {
    Directory dir;
    Archive a;
    KirinoTSWriteJob *job = nullptr;
    KirinoTSWriteOptions options{mode == 4};
    Faults fault{mode};
    CHECK_EQ(kirino::dvr::export_create(a.handle, &a.range, dir.file().c_str(), &options,
                                        fault.ops(), &job, nullptr),
             KIRINO_OK);
    CHECK_EQ(fault.opens, 0);
    auto result = drain(job);
    auto v = kirino_ts_write_result_view(result);
    auto expected = mode == 1   ? KIRINO_TS_WRITE_FAILED
                    : mode == 2 ? KIRINO_TS_FLUSH_FAILED
                    : mode == 3 ? KIRINO_TS_CLOSE_FAILED
                                : KIRINO_TS_STORAGE_SYNC_FAILED;
    CHECK_EQ(v->end, expected);
    CHECK(v->partial_file);
    CHECK_EQ(v->file_size, std::filesystem::file_size(dir.file()));
    CHECK_EQ(v->complete_packet_bytes, v->file_size / 188 * 188);
    CHECK_EQ(fault.closes, 1);
    if (mode == 1) {
      CHECK_EQ(v->file_size, 100u);
      CHECK_EQ(v->io_errno, ENOSPC);
    }
    kirino_ts_write_job_cancel(job);
    CHECK_EQ(kirino_ts_write_result_view(result)->end, expected);
    kirino_ts_write_job_release(job);
    kirino_ts_write_result_release(result);
  }
}

void test_normalized_export_and_pin_limit() {
  for (size_t stride : {192, 204}) {
    Directory dir;
    Archive a;
    auto original = a.input.bytes;
    kirino_dvr_release(a.handle);
    a.handle = nullptr;
    auto l = write_limits();
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &a.handle, nullptr), KIRINO_OK);
    Bytes wrapped;
    for (size_t n = 0; n < original.size(); n += 188) {
      if (stride == 192)
        wrapped.insert(wrapped.end(), 4, 0);
      wrapped.insert(wrapped.end(), original.begin() + n, original.begin() + n + 188);
      if (stride == 204)
        wrapped.insert(wrapped.end(), 16, 0);
    }
    CHECK_EQ(kirino_dvr_feed(a.handle, wrapped.data(), wrapped.size(), 0, nullptr), KIRINO_OK);
    KirinoDVRSnapshot *s = nullptr;
    CHECK_EQ(kirino_dvr_snapshot(a.handle, &s, nullptr), KIRINO_OK);
    a.range = kirino_dvr_snapshot_view(s)->ranges[0];
    kirino_dvr_snapshot_release(s);
    KirinoTSWriteJob *job = nullptr;
    KirinoTSWriteOptions options{true};
    CHECK_EQ(
        kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), &options, &job, nullptr),
        KIRINO_OK);
    auto result = drain(job);
    CHECK_EQ(read_file(dir.file()), original);
    CHECK(kirino_ts_write_result_view(result)->storage_sync_completed);
    kirino_ts_write_job_release(job);
    kirino_ts_write_result_release(result);
  }
  Directory dir;
  auto l = write_limits();
  l.max_export_pin_bytes = 188;
  Archive a(l);
  auto before = a.handle->budget->used();
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_LIMIT);
  CHECK(!job);
  CHECK(!std::filesystem::exists(dir.file()));
  CHECK_EQ(a.handle->budget->used(), before);
}

void test_blocked_write_does_not_hold_receive_lock_and_cancel_finishes_inflight() {
  for (bool cancel : {false, true}) {
    Directory dir;
    Archive a;
    auto expected = a.input.bytes;
    KirinoTSWriteJob *job = nullptr;

    struct Gate {
      std::promise<void> entered, release;
      std::shared_future<void> wait;
      bool first = true;
    } gate;

    gate.wait = gate.release.get_future().share();
    auto ops = kirino::dvr::FileOps::system();
    ops.context = &gate;
    ops.write = [](void *c, int fd, const void *p, size_t n) -> ssize_t {
      auto &g = *static_cast<Gate *>(c);
      if (g.first) {
        g.first = false;
        g.entered.set_value();
        g.wait.wait();
      }
      return ::write(fd, p, n);
    };
    CHECK_EQ(kirino::dvr::export_create(a.handle, &a.range, dir.file().c_str(), nullptr, ops, &job,
                                        nullptr),
             KIRINO_OK);
    auto worker =
        std::async(std::launch::async, [&] { return kirino_ts_write_job_step(job, nullptr); });
    gate.entered.get_future().wait();
    auto receiver = std::async(std::launch::async, [&] {
      for (unsigned n = 0; n < 40; ++n)
        a.input.add(0x1fff, {});
      a.feed();
    });
    bool progressed = receiver.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if (cancel)
      kirino_ts_write_job_cancel(job);
    gate.release.set_value();
    worker.get();
    receiver.get();
    CHECK(progressed);
    auto result = drain(job);
    CHECK_EQ(kirino_ts_write_result_view(result)->end,
             cancel ? KIRINO_TS_CANCELLED : KIRINO_TS_COMPLETED);
    CHECK_EQ(read_file(dir.file()), expected);
    kirino_ts_write_job_release(job);
    kirino_ts_write_result_release(result);
  }
}

void test_slow_export_owns_receipts_without_retaining_trimmed_index_quota() {
  auto l = write_limits();
  l.max_past_bytes = l.max_future_bytes = 188 * 32;
  l.max_index_bytes = 96 * 1024;
  l.max_index_entries = 32768;
  Directory dir;
  Archive a(l);
  auto expected = a.input.bytes;
  KirinoDVRSnapshot *held = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(a.handle, &held, nullptr), KIRINO_OK);
  const auto snapshot = kirino_dvr_snapshot_view(held)->ranges[0];
  std::weak_ptr<kirino::dvr::Lease> original = a.handle->ts_index()->points().front().lease;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(a.handle, &a.range, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  for (uint64_t n = 0; n < 1000; ++n) {
    a.input.headers();
    a.input.pcr(600000 + n * 9000);
    a.input.pes(600000 + n * 9000, mpeg2());
    if (n % 16 == 15)
      a.feed();
  }
  a.feed();
  CHECK(original.expired());
  KirinoDVRStatus status{};
  CHECK_EQ(kirino_dvr_status(a.handle, &status), KIRINO_OK);
  CHECK_EQ(status.last_history_end.kind, KIRINO_DVR_HISTORY_NONE);
  CHECK_EQ(status.reason, KIRINO_DVR_AVAILABLE);
  auto result = drain(job);
  const auto &range = kirino_ts_write_result_view(result)->actual_range;
  CHECK_EQ(read_file(dir.file()), expected);
  CHECK_EQ(range.begin.dvr_id, snapshot.begin.dvr_id);
  CHECK_EQ(range.begin.source.value, snapshot.begin.source.value);
  CHECK_EQ(range.begin.timeline_epoch, snapshot.begin.timeline_epoch);
  CHECK_EQ(range.begin.index_revision, snapshot.begin.index_revision);
  CHECK_EQ(range.end.index_revision, snapshot.end.index_revision);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_snapshot_release(held);
}

int main() {
  try {
    test_slow_export_owns_receipts_without_retaining_trimmed_index_quota();
    test_export_preserves_all_pid_packets_without_synthetic_prefix();
    test_export_admission_precedes_exclusive_create();
    test_export_pin_survives_eviction_without_blocking_feed();
    test_cancel_before_first_step_creates_no_file();
    test_completed_job_does_not_retain_entire_archive();
    test_short_write_enospc_flush_close_and_cancel_results();
    test_normalized_export_and_pin_limit();
    test_blocked_write_does_not_hold_receive_lock_and_cancel_finishes_inflight();
    std::cout << "dvr_export: 9 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
