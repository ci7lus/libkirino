// SPDX-License-Identifier: MPL-2.0
#include "dvr/archive.hpp"
#include "dvr/transport_index.hpp"
#include "dvr_fixture.hpp"
#include <chrono>
#include <iostream>
using namespace dvr_test;

int main() {
  try {
    KirinoDVRLimits limits{};
    limits.max_total_bytes = 4 * 1024 * 1024;
    limits.max_past_bytes = 188 * 256;
    limits.max_index_bytes = 1024 * 1024;
    limits.max_index_entries = 512;
    limits.max_bootstrap_bytes = 65536;
    limits.max_snapshot_bytes = 65536;
    limits.max_readers = 2;
    limits.max_reader_bytes = 65536;
    KirinoDVR *d = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
    Stream stream;
    uint64_t offset = 0;
    size_t packets = 0;
    std::vector<int64_t> timings;
    timings.reserve(7813);
    auto payload = mpeg2();
    for (unsigned n = 0; n < 250000; ++n) {
      stream.headers();
      stream.pcr(90000 + uint64_t(n) * 3003);
      stream.pes(90000 + uint64_t(n) * 3003, payload);
      if (n % 32 != 31 && n != 249999)
        continue;
      auto start = std::chrono::steady_clock::now();
      CHECK_EQ(kirino_dvr_feed(d, stream.bytes.data(), stream.bytes.size(), offset, nullptr),
               KIRINO_OK);
      auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
      CHECK(elapsed < 5000000);
      timings.push_back(elapsed);
      offset += stream.bytes.size();
      packets += stream.bytes.size() / 188;
      stream.bytes.clear();
    }
    CHECK_EQ(packets, 1000000u);
    CHECK_EQ(d->store->capacity_bytes(), 188 * 256u);
    CHECK_GT(d->store->begin(), 188 * 999000u);
    CHECK_GT(d->ts_index()->points().size(), 0u);
    KirinoDVRMemoryUsage memory{};
    CHECK_EQ(kirino_dvr_memory_usage(d, &memory), KIRINO_OK);
    CHECK_LE(memory.peak_bytes, limits.max_total_bytes);
    std::sort(timings.begin(), timings.end());
    std::cout << "{\"packets\":" << packets << ",\"bytes\":" << offset
              << ",\"retained_begin\":" << d->store->begin()
              << ",\"points\":" << d->ts_index()->points().size()
              << ",\"peak_bytes\":" << memory.peak_bytes
              << ",\"feed_us_p50\":" << timings[timings.size() / 2]
              << ",\"feed_us_p95\":" << timings[timings.size() * 95 / 100]
              << ",\"feed_us_max\":" << timings.back()
              << ",\"errors\":0,\"max_chunk_bytes\":24064}\n";
    kirino_dvr_release(d);
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
