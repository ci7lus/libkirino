// SPDX-License-Identifier: MPL-2.0
#include "dvr/remote_cache.hpp"
#include "dvr_fixture.hpp"
#include "timing/dvr_clock.hpp"
#include <iostream>
using namespace dvr_test;

static KirinoDVRLimits cache_limits() {
  KirinoDVRLimits limits{};
  limits.max_total_bytes = 8 * 1024 * 1024;
  limits.max_index_bytes = 2 * 1024 * 1024;
  limits.max_index_entries = 1024;
  limits.max_snapshot_bytes = 65536;
  limits.max_bootstrap_bytes = 65536;
  limits.max_readers = 4;
  limits.max_reader_bytes = 65536;
  return limits;
}

void test_retained_range_tracks_raw_offsets_and_reset() {
  auto limits = cache_limits();
  constexpr uint64_t capacity = 188 * 64;
  constexpr uint64_t start = uint64_t{1} << 34;
  KirinoRemoteCache *cache = nullptr;
  CHECK_EQ(kirino_remote_cache_create(nullptr, capacity + 1, &limits, &cache, nullptr), KIRINO_OK);
  uint64_t begin = 0, end = 0;
  CHECK(!kirino_remote_cache_retained_range(cache, &begin, &end));
  Bytes data(capacity + 7, 0xff);
  CHECK_EQ(kirino_remote_cache_feed(cache, data.data(), data.size(), start, nullptr), KIRINO_OK);
  CHECK(kirino_remote_cache_retained_range(cache, &begin, &end));
  CHECK_EQ(begin, start + 7);
  CHECK_EQ(end, start + data.size());
  CHECK_EQ(kirino_remote_cache_feed(cache, data.data(), 37, 42, nullptr), KIRINO_OK);
  CHECK(kirino_remote_cache_retained_range(cache, &begin, &end));
  CHECK_EQ(begin, 42u);
  CHECK_EQ(end, 79u);
  kirino_remote_cache_cancel(cache);
  CHECK(!kirino_remote_cache_retained_range(cache, &begin, &end));
  kirino_remote_cache_release(cache);
}

void test_raw_cache_replays_original_wrappers_and_keeps_pin_on_receive() {
  for (size_t stride : {188, 192, 204}) {
    auto limits = cache_limits();
    constexpr size_t capacity = 188 * 193;
    KirinoRemoteCache *cache = nullptr;
    CHECK_EQ(kirino_remote_cache_create(nullptr, capacity, &limits, &cache, nullptr), KIRINO_OK);
    Stream stream;
    for (uint64_t n = 0; n < 40; ++n) {
      stream.headers();
      stream.pcr(90000 + n * 9000);
      stream.pes(90000 + n * 9000, mpeg2());
    }
    auto raw = clock_test::wrap(stream.bytes, stride);
    CHECK_EQ(kirino_remote_cache_feed(cache, raw.data(), raw.size(), 0, nullptr), KIRINO_OK);
    uint64_t begin = 0, end = 0;
    CHECK(kirino_remote_cache_retained_range(cache, &begin, &end));
    CHECK_EQ(begin, 0u);
    CHECK_EQ(end, raw.size());
    KirinoDVRReaderResult result{};
    CHECK_EQ(kirino_remote_cache_reader_create(cache, {108000, 90000, 0, true}, &result, nullptr),
             KIRINO_OK);
    CHECK_EQ(result.reason, KIRINO_DVR_AVAILABLE);
    CHECK(result.reader);
    CHECK_EQ(result.clock.coordinate_kind, KIRINO_DVR_RAW_HTTP);
    CHECK(kirino::time::valid_dvr_clock(result.clock, result.clock.source, 100));
    auto source = kirino_dvr_reader_source(result.reader);
    Bytes replay(raw.size());
    size_t count = 0;
    for (;;) {
      auto read = source.read(source.context, replay.data() + count, replay.size() - count);
      if (read.status == KIRINO_END)
        break;
      CHECK_EQ(read.status, KIRINO_OK);
      count += read.count;
      if (count == replay.size())
        break;
    }
    replay.resize(count);
    CHECK_EQ(replay, Bytes(raw.begin() + result.clock.bootstrap_begin, raw.end()));
    CHECK_EQ(source.seek(source.context, result.clock.bootstrap_begin, KIRINO_SEEK_SET).status,
             KIRINO_OK);
    Bytes more(capacity, 0xff);
    CHECK_EQ(kirino_remote_cache_feed(cache, more.data(), more.size(), raw.size(), nullptr),
             KIRINO_OK);
    CHECK(kirino_remote_cache_retained_range(cache, &begin, &end));
    CHECK_EQ(begin, raw.size());
    CHECK_EQ(end, raw.size() + capacity);
    Bytes pinned(replay.size());
    auto read = source.read(source.context, pinned.data(), pinned.size());
    pinned.resize(read.count);
    CHECK_EQ(pinned, Bytes(replay.begin(), replay.begin() + pinned.size()));
    constexpr size_t page = kirino::dvr::BytePageRing::page_size;
    for (size_t at : {2 * page, page - 1, raw.size() - 1, page}) {
      CHECK_EQ(source.seek(source.context, at, KIRINO_SEEK_SET).status, KIRINO_OK);
      Bytes part(256);
      auto result = source.read(source.context, part.data(), part.size());
      CHECK_EQ(result.status, KIRINO_OK);
      CHECK_EQ(result.physical_offset, at);
      auto end = std::min(at + part.size(), raw.size());
      CHECK_EQ(result.count, end - at);
      CHECK(std::equal(part.begin(), part.begin() + result.count, raw.begin() + at));
    }
    kirino_dvr_reader_release(result.reader);
    kirino_remote_cache_release(cache);
  }
}

void test_past_only_capacity_and_independent_reader_cancellation() {
  auto limits = cache_limits();
  limits.max_future_bytes = 188 * 32;
  for (uint64_t past : {uint64_t(0), uint64_t(188 * 64 + 1)}) {
    KirinoRemoteCache *cache = nullptr;
    CHECK_EQ(kirino_remote_cache_create(nullptr, past, &limits, &cache, nullptr), KIRINO_OK);
    CHECK_EQ(cache->limits.max_future_bytes, 0u);
    CHECK_EQ(bool(cache->ring), past != 0);
    if (cache->ring)
      CHECK_EQ(cache->ring->capacity_bytes(), 188 * 64u);
    Stream s;
    for (uint64_t n = 0; n < 5; ++n) {
      s.headers();
      s.pcr(90000 + n * 9000);
      s.pes(90000 + n * 9000, mpeg2());
    }
    CHECK_EQ(kirino_remote_cache_feed(cache, s.bytes.data(), s.bytes.size(), 0, nullptr),
             KIRINO_OK);
    uint64_t begin = 0, end = 0;
    CHECK_EQ(kirino_remote_cache_retained_range(cache, &begin, &end), past != 0);
    KirinoDVRReaderResult reader{};
    CHECK_EQ(kirino_remote_cache_reader_create(cache, {108000, 90000, 0, true}, &reader, nullptr),
             KIRINO_OK);
    if (!past)
      CHECK_EQ(reader.reason, KIRINO_DVR_DISABLED);
    else {
      CHECK(reader.reader);
      auto source = kirino_dvr_reader_source(reader.reader);
      source.cancel(source.context);
      uint8_t bytes[188];
      CHECK_EQ(source.read(source.context, bytes, 188).status, KIRINO_CANCELLED);
      auto offset = s.bytes.size();
      s.headers();
      s.pcr(140000);
      s.pes(140000, mpeg2());
      CHECK_EQ(kirino_remote_cache_feed(cache, s.bytes.data() + offset, s.bytes.size() - offset,
                                        offset, nullptr),
               KIRINO_OK);
      KirinoDVRMemoryUsage usage{};
      CHECK_EQ(kirino_remote_cache_memory_usage(cache, &usage), KIRINO_OK);
      CHECK_LE(usage.peak_bytes, limits.max_total_bytes);
      kirino_dvr_reader_release(reader.reader);
    }
    kirino_remote_cache_release(cache);
  }
}

void test_range_lookup_avoids_point_sized_scratch_and_obeys_total_budget() {
  KirinoDVRLimits limits{};
  limits.max_total_bytes = 8 * 1024 * 1024;
  limits.max_index_bytes = 2 * 1024 * 1024;
  limits.max_index_entries = 2048;
  limits.max_snapshot_bytes = 65536;
  limits.max_bootstrap_bytes = 65536;
  limits.max_readers = 4;
  limits.max_reader_bytes = 65536;
  KirinoRemoteCache *c = nullptr;
  CHECK_EQ(kirino_remote_cache_create(nullptr, 188 * 4096, &limits, &c, nullptr), KIRINO_OK);
  Stream s;
  for (uint64_t n = 0; n < 1000; ++n) {
    s.headers();
    s.pcr(90000 + n * 3003);
    s.pes(90000 + n * 3003, mpeg2());
  }
  CHECK_EQ(kirino_remote_cache_feed(c, s.bytes.data(), s.bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(c->index->points().size(), 1000u);
  auto credit = c->budget->reserve(size_t(limits.max_total_bytes) - c->budget->used() - 65536);
  KirinoDVRReaderResult reader{};
  auto target = KirinoTime{90000 + 999 * 3003, 90000, 0, true};
  CHECK_EQ(kirino_remote_cache_reader_create(c, target, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  kirino_dvr_reader_release(reader.reader);
  reader = {};
  auto remainder = c->budget->reserve(65535);
  CHECK_EQ(kirino_remote_cache_reader_create(c, target, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_LIMIT);
  CHECK(!reader.reader);
  remainder.reset();
  credit.reset();
  CHECK_EQ(kirino_remote_cache_reader_create(c, target, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  kirino_dvr_reader_release(reader.reader);
  // A failed non-contiguous feed invalidates the old ring even if it still owns pages.
  credit = c->budget->reserve(size_t(limits.max_total_bytes) - c->budget->used());
  uint64_t begin = 0, end = 0;
  CHECK(kirino_remote_cache_retained_range(c, &begin, &end));
  CHECK_EQ(kirino_remote_cache_feed(c, s.bytes.data(), 188, 0, nullptr), KIRINO_LIMIT);
  CHECK(!kirino_remote_cache_retained_range(c, &begin, &end));
  kirino_remote_cache_release(c);
}

void test_automatic_index_limit_survives_direct_cache_reset() {
  KirinoDVRLimits limits{};
  limits.max_total_bytes = 8 * 1024 * 1024;
  limits.max_index_bytes = 2 * 1024 * 1024;
  limits.max_index_entries = KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES;
  limits.max_snapshot_bytes = 65536;
  limits.max_bootstrap_bytes = 65536;
  limits.max_readers = 4;
  limits.max_reader_bytes = 65536;
  KirinoRemoteCache *cache = nullptr;
  CHECK_EQ(kirino_remote_cache_create(nullptr, 188 * 128, &limits, &cache, nullptr), KIRINO_OK);
  CHECK_EQ(cache->limits.max_index_entries, 11915u);
  cache->reset(4096);
  CHECK_EQ(cache->limits.max_index_entries, 11915u);
  Stream stream;
  for (uint64_t n = 0; n < 8; ++n) {
    stream.headers();
    stream.pcr(90000 + n * 9000);
    stream.pes(90000 + n * 9000, mpeg2());
  }
  CHECK_EQ(kirino_remote_cache_feed(cache, stream.bytes.data(), stream.bytes.size(), 4096, nullptr),
           KIRINO_OK);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_remote_cache_reader_create(cache, {108000, 90000, 0, true}, &reader, nullptr),
           KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
  CHECK(reader.reader);
  CHECK_EQ(reader.clock.bootstrap_begin, 4096 + 2 * 4 * 188);
  kirino_dvr_reader_release(reader.reader);
  kirino_remote_cache_release(cache);
}

int main() {
  try {
    test_automatic_index_limit_survives_direct_cache_reset();
    test_retained_range_tracks_raw_offsets_and_reset();
    test_raw_cache_replays_original_wrappers_and_keeps_pin_on_receive();
    test_past_only_capacity_and_independent_reader_cancellation();
    test_range_lookup_avoids_point_sized_scratch_and_obeys_total_budget();
    std::cout << "remote_cache: 4 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
