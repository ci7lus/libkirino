// SPDX-License-Identifier: MPL-2.0
#include "dvr/archive.hpp"
#include "dvr_fixture.hpp"
#include "transport/ts_framer.hpp"
#include <iostream>
#include <limits>
using namespace dvr_test;
using namespace kirino::dvr;

struct Packets : kirino::transport::PacketSink {
  Bytes bytes;
  std::vector<uint64_t> offsets;
  size_t gaps = 0;

  void packet(std::span<const uint8_t> p, uint64_t offset, size_t) override {
    bytes.insert(bytes.end(), p.begin(), p.end());
    offsets.push_back(offset);
  }

  void gap(uint64_t) override { ++gaps; }
};

void test_wrappers_fragmented_input_preserve_every_pid() {
  for (size_t stride : {188, 192, 204}) {
    auto input = transport(stride);
    Packets sink;
    kirino::transport::TSFramer framer;
    for (size_t n = 0; n < input.size(); ++n) {
      framer.feed({&input[n], 1}, 700 + uint64_t(n), false, sink);
      CHECK_LE(framer.buffered_bytes(), 409u);
    }
    framer.feed({}, 700 + uint64_t(input.size()), true, sink);
    CHECK_EQ(sink.bytes, transport(188));
    CHECK_EQ(sink.offsets.size(), 12u);
    for (size_t n = 0; n < 12; ++n)
      CHECK_EQ(sink.offsets[n], 700 + n * stride + (stride == 192 ? 4 : 0));
    CHECK_EQ(sink.gaps, 0u);
  }
}

void test_pages_wrap_and_total_lease_survives_producer() {
  auto budget = std::make_shared<Budget>(100000);
  std::shared_ptr<const Page> retained;
  {
    BytePageRing ring(188 * 5, budget);
    auto first = transport(188, 5);
    ring.append(first, 1000);
    retained = ring.page_at(1000);
    CHECK(retained != nullptr);
    auto more = transport(188, 3);
    ring.append(more, 1940);
    CHECK_EQ(ring.begin(), 1564u);
    CHECK_EQ(ring.end(), 2504u);
    Bytes result(940);
    CHECK_EQ(ring.copy(1564, result), 940u);
    Bytes want(first.begin() + 564, first.end());
    want.insert(want.end(), more.begin(), more.end());
    CHECK_EQ(result, want);
    CHECK_EQ(ring.copy(1000, result), 0u);
    CHECK_EQ(retained->data[0], 0x47);
    CHECK_LE(ring.capacity_bytes(), 940u);
  }
  CHECK_GT(budget->used(), 0u);
  CHECK_EQ(retained->data[0], 0x47);
  retained.reset();
  CHECK_EQ(budget->used(), 0u);
}

KirinoDVRLimits limits() {
  KirinoDVRLimits l{};
  l.max_total_bytes = 1024 * 1024;
  l.max_past_bytes = 188 * 8;
  l.max_future_bytes = 188 * 4;
  l.max_index_bytes = 16384;
  l.max_index_entries = 32;
  l.max_bootstrap_bytes = 4096;
  l.max_readers = 2;
  l.max_reader_bytes = 4096;
  l.max_jobs = 2;
  l.max_export_pin_bytes = 4096;
  l.max_writer_queue_bytes = 4096;
  l.max_snapshot_bytes = 4096;
  return l;
}

void test_past_future_limits_and_overflow() {
  auto l = limits();
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  auto input = transport(204, 80);
  CHECK_EQ(kirino_dvr_feed(d, input.data(), input.size(), 17, nullptr), KIRINO_OK);
  CHECK_LE(d->store->capacity_bytes(), 188u * 12);
  CHECK_EQ(d->store->end() - d->store->begin(), 188u * 12);
  CHECK_LE(d->budget->used(), l.max_total_bytes);
  KirinoDVRBytes *lease = nullptr;
  CHECK_EQ(kirino_dvr_reserve_bytes(d, 333, &lease, nullptr), KIRINO_OK);
  auto budget = d->budget;
  kirino_dvr_release(d);
  CHECK_GT(budget->used(), 0u);
  kirino_dvr_bytes_release(lease);
  CHECK_EQ(budget->used(), 0u);
  for (auto values : {std::pair<uint64_t, uint64_t>{187, 188}, {188, 187}, {UINT64_MAX, 188}}) {
    l = limits();
    l.max_past_bytes = values.first;
    l.max_future_bytes = values.second;
    d = reinterpret_cast<KirinoDVR *>(1);
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_INVALID_DATA);
    CHECK_EQ(d, nullptr);
  }
}

void test_zero_capacity_allocates_no_history_pages() {
  auto l = limits();
  l.max_past_bytes = 0;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  auto input = transport(188);
  CHECK_EQ(kirino_dvr_feed(d, input.data(), input.size(), 0, nullptr), KIRINO_OK);
  CHECK(d->store == nullptr);
  CHECK(d->framer == nullptr);
  CHECK_GT(d->budget->used(), 0u);
  kirino_dvr_release(d);
}

void test_partial_packet_and_sync_gap() {
  Packets sink;
  kirino::transport::TSFramer framer;
  auto input = transport(188, 4);
  input.insert(input.end(), 188, 0);
  auto tail = transport(188, 5);
  input.insert(input.end(), tail.begin(), tail.end());
  input.insert(input.end(), 187, 0x55);
  framer.feed(input, 0, true, sink);
  CHECK_EQ(sink.bytes.size(), 9u * 188);
  CHECK_EQ(sink.gaps, 1u);
}

void test_finish_flushes_short_input_and_rejects_terminal_feed() {
  auto l = limits();
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  auto input = transport(188, 1);
  CHECK_EQ(kirino_dvr_feed(d, input.data(), input.size(), 700, nullptr), KIRINO_OK);
  CHECK_EQ(d->store->end(), 0u);
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  CHECK_EQ(d->store->end(), 188u);
  CHECK_EQ(kirino_dvr_feed(d, input.data(), input.size(), 888, nullptr), KIRINO_END);
  kirino_dvr_release(d);
}

void test_ring_pages_preserve_exact_bytes_across_many_wraps() {
  auto budget = std::make_shared<Budget>(100000);
  BytePageRing ring(188 * 137, budget);
  Bytes reference;
  uint64_t offset = 31;
  for (unsigned n = 0; n < 1500; ++n) {
    Bytes bytes(1 + n % 701, uint8_t(n));
    reference.insert(reference.end(), bytes.begin(), bytes.end());
    if (reference.size() > 188 * 137)
      reference.erase(reference.begin(), reference.end() - 188 * 137);
    ring.append(bytes, offset);
    offset += bytes.size();
    Bytes actual(reference.size());
    CHECK_EQ(ring.copy(ring.begin(), actual), reference.size());
    CHECK_EQ(actual, reference);
  }
  CHECK_LE(budget->peak(), 100000u);
}

void test_bound_scope_is_immutable_after_first_feed() {
  auto l = limits();
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  CHECK(kirino_dvr_identity(d));
  KirinoDVRWindowResult window{};
  CHECK_EQ(kirino_dvr_window(d, &window), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, KirinoSourceID{12}, 3, 4, nullptr), KIRINO_OK);
  auto bytes = transport(188, 4);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, KirinoSourceID{13}, 3, 4, nullptr), KIRINO_INVALID_DATA);
  kirino_dvr_release(d);
}

int main() {
  try {
    test_wrappers_fragmented_input_preserve_every_pid();
    test_pages_wrap_and_total_lease_survives_producer();
    test_past_future_limits_and_overflow();
    test_zero_capacity_allocates_no_history_pages();
    test_partial_packet_and_sync_gap();
    test_finish_flushes_short_input_and_rejects_terminal_feed();
    test_ring_pages_preserve_exact_bytes_across_many_wraps();
    test_bound_scope_is_immutable_after_first_feed();
    std::cout << "dvr_store: 8 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
