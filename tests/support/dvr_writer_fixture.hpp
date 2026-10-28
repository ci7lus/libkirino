// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "dvr/export_job.hpp"
#include "dvr_fixture.hpp"
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace dvr_test {
struct Directory {
  std::string path;

  Directory() {
    char name[] = "/tmp/libkirino-dvr-XXXXXX";
    auto result = mkdtemp(name);
    CHECK(result);
    path = result;
  }

  ~Directory() { std::filesystem::remove_all(path); }

  std::string file() const { return path + "/saved.ts"; }
};

inline Bytes read_file(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}

inline KirinoDVRLimits write_limits() {
  KirinoDVRLimits l{};
  l.max_total_bytes = 4 * 1024 * 1024;
  l.max_past_bytes = 188 * 64;
  l.max_future_bytes = 188 * 64;
  l.max_index_bytes = 1024 * 1024;
  l.max_index_entries = 256;
  l.max_bootstrap_bytes = 65536;
  l.max_snapshot_bytes = 65536;
  l.max_readers = 4;
  l.max_reader_bytes = 65536;
  l.max_jobs = 4;
  l.max_export_pin_bytes = 188 * 128;
  l.max_writer_queue_bytes = 65536;
  return l;
}

struct Archive {
  KirinoDVR *handle = nullptr;
  Stream input;
  KirinoDVRRange range{};
  size_t fed = 0;

  explicit Archive(KirinoDVRLimits l = write_limits()) {
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &handle, nullptr), KIRINO_OK);
    for (unsigned n = 0; n < 5; ++n) {
      input.headers();
      input.pcr(90000 + n * 90000);
      input.pes(90000 + n * 90000, mpeg2());
    }
    feed();
    KirinoDVRSnapshot *s = nullptr;
    CHECK_EQ(kirino_dvr_snapshot(handle, &s, nullptr), KIRINO_OK);
    auto v = kirino_dvr_snapshot_view(s);
    CHECK_GT(v->range_count, 0u);
    range = v->ranges[0];
    kirino_dvr_snapshot_release(s);
  }

  void feed() {
    CHECK_EQ(
        kirino_dvr_feed(handle, input.bytes.data() + fed, input.bytes.size() - fed, fed, nullptr),
        KIRINO_OK);
    fed = input.bytes.size();
  }

  ~Archive() { kirino_dvr_release(handle); }
};

inline KirinoTSWriteResult *drain(KirinoTSWriteJob *job) {
  for (unsigned n = 0; n < 10000; ++n) {
    auto status = kirino_ts_write_job_step(job, nullptr);
    if (status == KIRINO_END) {
      KirinoTSWriteResult *result = nullptr;
      CHECK_EQ(kirino_ts_write_job_result(job, &result, nullptr), KIRINO_OK);
      return result;
    }
    CHECK(status == KIRINO_OK || status == KIRINO_AGAIN);
  }
  CHECK(false);
  return nullptr;
}
} // namespace dvr_test
