// SPDX-License-Identifier: MPL-2.0
#include "dvr/archive.hpp"
#include "dvr/transport_index.hpp"
#include "dvr_fixture.hpp"
#include <chrono>
#include <future>
#include <iostream>
using namespace dvr_test;

KirinoDVRLimits reader_limits(uint64_t past = 188 * 64, uint64_t future = 188 * 64) {
  KirinoDVRLimits l{};
  l.max_total_bytes = 4 * 1024 * 1024;
  l.max_past_bytes = past;
  l.max_future_bytes = future;
  l.max_index_bytes = 1024 * 1024;
  l.max_index_entries = 256;
  l.max_bootstrap_bytes = 65536;
  l.max_snapshot_bytes = 65536;
  l.max_readers = 2;
  l.max_reader_bytes = 65536;
  l.max_jobs = 2;
  l.max_export_pin_bytes = 65536;
  l.max_writer_queue_bytes = 65536;
  return l;
}

KirinoDVR *create(const KirinoDVRLimits &l) {
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  return d;
}

void append(KirinoDVR *d, const Stream &s, size_t &at) {
  CHECK_EQ(kirino_dvr_feed(d, s.bytes.data() + at, s.bytes.size() - at, at, nullptr), KIRINO_OK);
  at = s.bytes.size();
}

void initial(Stream &s) {
  for (unsigned n = 0; n < 5; ++n) {
    s.headers();
    s.pcr(90000 + n * 90000);
    s.pes(90000 + n * 90000, mpeg2());
  }
}

void test_fixed_window_preserves_past_and_counts_existing_lookahead() {
  auto d = create(reader_limits(188 * 8, 188 * 4));
  Stream s;
  initial(s);
  s.add(0x1fff, {});
  s.add(0x1fff, {});
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRWindowResult w{};
  CHECK_EQ(dvr_test::enter_window(d, &pos, &w, nullptr), KIRINO_OK);
  CHECK_EQ(w.state, KIRINO_DVR_ACTIVE);
  CHECK_EQ(w.begin_offset, 12u * 188);
  CHECK_EQ(w.limit_offset, 24u * 188);
  CHECK_EQ(w.accepted_end, 22u * 188);
  Bytes before(8 * 188);
  CHECK_EQ(d->store->copy(12 * 188, before), before.size());
  for (unsigned n = 0; n < 10; ++n)
    s.add(0x1fff, {});
  append(d, s, at);
  KirinoDVRSnapshot *snap = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(d, &snap, nullptr), KIRINO_OK);
  auto v = kirino_dvr_snapshot_view(snap);
  CHECK_EQ(v->window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(v->retained_end, 24u * 188);
  CHECK_EQ(v->window.reason, KIRINO_DVR_FUTURE_LIMIT);
  Bytes after(8 * 188);
  CHECK_EQ(d->store->copy(12 * 188, after), after.size());
  CHECK_EQ(before, after);
  CHECK_EQ(kirino_dvr_resume_rolling(d, nullptr), KIRINO_END);
  kirino_dvr_snapshot_release(snap);
  kirino_dvr_release(d);
}

void test_reader_tail_wait_finish_cancel() {
  auto d = create(reader_limits());
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult out{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK(out.reader);
  auto source = kirino_dvr_reader_source(out.reader);
  Bytes bytes(20000);
  auto first = source.read(source.context, bytes.data(), bytes.size());
  CHECK_EQ(first.status, KIRINO_OK);
  auto waiter = std::async(std::launch::async,
                           [&] { return source.read(source.context, bytes.data(), bytes.size()); });
  CHECK_EQ(waiter.wait_for(std::chrono::milliseconds(30)), std::future_status::timeout);
  s.pes(600000, mpeg2());
  append(d, s, at);
  CHECK_EQ(waiter.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  CHECK_EQ(waiter.get().status, KIRINO_OK);
  source.cancel(source.context);
  CHECK_EQ(source.read(source.context, bytes.data(), bytes.size()).status, KIRINO_CANCELLED);
  CHECK_EQ(kirino_dvr_reader_reason(out.reader), KIRINO_DVR_CANCELLED);
  kirino_dvr_reader_release(out.reader);
  kirino_dvr_release(d);
}

void test_reader_admission_rechecks_identity_and_eviction() {
  auto d = create(reader_limits(188 * 8, 188 * 4));
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult out{};
  auto wrong = pos;
  ++wrong.source.value;
  CHECK_EQ(kirino_dvr_reader_create(d, &wrong, &out, nullptr), KIRINO_OK);
  CHECK_EQ(out.reason, KIRINO_DVR_STALE_IDENTITY);
  CHECK(!out.reader);
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK(out.reader);
  for (unsigned n = 0; n < 30; ++n)
    s.add(0x1fff, {});
  append(d, s, at);
  Bytes bytes(188);
  auto src = kirino_dvr_reader_source(out.reader);
  CHECK_EQ(src.read(src.context, bytes.data(), bytes.size()).status, KIRINO_LIMIT);
  CHECK_EQ(kirino_dvr_reader_reason(out.reader), KIRINO_DVR_POSITION_EVICTED);
  kirino_dvr_reader_release(out.reader);
  kirino_dvr_release(d);
}

void test_zero_future_seals_at_presented_pes_end() {
  auto d = create(reader_limits(188 * 32, 0));
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRWindowResult w{};
  CHECK_EQ(dvr_test::enter_window(d, &pos, &w, nullptr), KIRINO_OK);
  CHECK_EQ(w.state, KIRINO_DVR_SEALED);
  CHECK_EQ(w.limit_offset, 20u * 188);
  CHECK_EQ(w.accepted_end, 20u * 188);
  KirinoDVRReaderResult out{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK(out.reader);
  auto src = kirino_dvr_reader_source(out.reader);
  Bytes data(20000);
  CHECK_EQ(src.read(src.context, data.data(), data.size()).status, KIRINO_OK);
  CHECK_EQ(src.read(src.context, data.data(), data.size()).status, KIRINO_END);
  kirino_dvr_reader_release(out.reader);
  kirino_dvr_release(d);
}

void test_reader_continues_across_version_only_pmt_update() {
  auto d = create(reader_limits());
  Stream stream;
  initial(stream);
  size_t at = 0;
  append(d, stream, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult result{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &result, nullptr), KIRINO_OK);
  CHECK(result.reader);
  auto source = kirino_dvr_reader_source(result.reader);
  Bytes bytes(20000);
  CHECK_EQ(source.read(source.context, bytes.data(), bytes.size()).status, KIRINO_OK);

  auto old_end = at;
  stream.headers(1);
  stream.pcr(540000);
  stream.pes(540000, mpeg2());
  append(d, stream, at);
  for (size_t offset = old_end; offset < at;) {
    auto read = source.read(source.context, bytes.data(), at - offset);
    CHECK_EQ(read.status, KIRINO_OK);
    CHECK(read.count > 0 && read.count <= at - offset);
    CHECK(std::equal(bytes.begin(), bytes.begin() + read.count, stream.bytes.begin() + offset));
    offset += read.count;
  }

  stream.headers(2, 0x1b);
  append(d, stream, at);
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  // The PAT preceding the changed PMT may still be available to this reader.
  auto status = source.read(source.context, bytes.data(), bytes.size()).status;
  if (status == KIRINO_OK)
    status = source.read(source.context, bytes.data(), bytes.size()).status;
  CHECK_EQ(status, KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_dvr_reader_reason(result.reader), KIRINO_DVR_TIMELINE_BOUNDARY);
  kirino_dvr_reader_release(result.reader);
  kirino_dvr_release(d);
}

void test_reader_never_crosses_timeline_boundary() {
  auto d = create(reader_limits());
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult out{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK(out.reader);
  auto src = kirino_dvr_reader_source(out.reader);
  Bytes bytes(20000);
  CHECK_EQ(src.read(src.context, bytes.data(), bytes.size()).status, KIRINO_OK);
  Bytes damage(188, 0);
  CHECK_EQ(kirino_dvr_feed(d, damage.data(), damage.size(), at, nullptr), KIRINO_OK);
  auto waiter = std::async(std::launch::async,
                           [&] { return src.read(src.context, bytes.data(), bytes.size()); });
  bool ready = waiter.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  if (!ready)
    src.cancel(src.context);
  auto result = waiter.get();
  CHECK(ready);
  CHECK_EQ(result.status, KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_dvr_reader_reason(out.reader), KIRINO_DVR_TIMELINE_BOUNDARY);
  kirino_dvr_reader_release(out.reader);
  kirino_dvr_release(d);
}

void test_owner_cancel_stops_reader_with_pending_bytes() {
  auto d = create(reader_limits());
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult out{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK(out.reader);
  kirino_dvr_cancel(d);
  auto src = kirino_dvr_reader_source(out.reader);
  Bytes bytes(188);
  CHECK_EQ(src.read(src.context, bytes.data(), bytes.size()).status, KIRINO_CANCELLED);
  kirino_dvr_reader_release(out.reader);
  kirino_dvr_release(d);
}

void test_reader_limit_and_retained_source_lifetime() {
  auto d = create(reader_limits());
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult a{}, b{}, c{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &a, nullptr), KIRINO_OK);
  CHECK(a.reader);
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &b, nullptr), KIRINO_OK);
  CHECK(b.reader);
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &c, nullptr), KIRINO_OK);
  CHECK(!c.reader);
  CHECK_EQ(c.reason, KIRINO_DVR_LIMIT);
  auto src = kirino_dvr_reader_source(a.reader);
  src.retain(src.context);
  kirino_dvr_reader_release(a.reader);
  kirino_dvr_reader_release(b.reader);
  kirino_dvr_release(d);
  Bytes bytes(13);
  auto result = src.read(src.context, bytes.data(), bytes.size());
  CHECK_EQ(result.status, KIRINO_OK);
  CHECK_EQ(result.count, 13u);
  src.release(src.context);
}

void test_bootstrap_before_epoch_boundary_is_not_admitted() {
  auto d = create(reader_limits());
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  s.pcr(600000, 0, true);
  s.pes(600000, mpeg2());
  append(d, s, at);
  auto newest = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult unavailable{};
  CHECK_EQ(kirino_dvr_reader_create(d, &newest, &unavailable, nullptr), KIRINO_OK);
  CHECK_EQ(unavailable.reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  CHECK_EQ(unavailable.reader, nullptr);
  s.headers();
  s.pcr(690000);
  s.pes(690000, mpeg2());
  append(d, s, at);
  CHECK_EQ(d->ts_index()->position(d->ts_index()->points().back()).ts.pts90k, 690000);
  KirinoDVRReaderResult resumed{};
  auto resumed_position = d->ts_index()->position(d->ts_index()->points().back());
  CHECK_EQ(kirino_dvr_reader_create(d, &resumed_position, &resumed, nullptr), KIRINO_OK);
  CHECK_EQ(resumed.reason, KIRINO_DVR_AVAILABLE);
  CHECK(resumed.reader);
  kirino_dvr_reader_release(resumed.reader);
  kirino_dvr_release(d);
}

void test_zero_capacity_returns_disabled() {
  auto d = create(reader_limits(0, 188 * 10));
  KirinoDVRReaderResult out{};
  KirinoDVRPosition pos{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK_EQ(out.reason, KIRINO_DVR_DISABLED);
  CHECK(!out.reader);
  kirino_dvr_release(d);
}

void test_slow_reader_fails_without_stopping_other_consumers() {
  auto d = create(reader_limits(188 * 8, 188 * 4));
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRReaderResult slow{}, fast{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &slow, nullptr), KIRINO_OK);
  CHECK(slow.reader);
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &fast, nullptr), KIRINO_OK);
  CHECK(fast.reader);
  auto a = kirino_dvr_reader_source(slow.reader), b = kirino_dvr_reader_source(fast.reader);
  Bytes bytes(20000);
  CHECK_EQ(b.read(b.context, bytes.data(), bytes.size()).status, KIRINO_OK);
  for (unsigned n = 0; n < 5; ++n) {
    for (unsigned k = 0; k < 4; ++k)
      s.add(0x1fff, {});
    append(d, s, at);
    CHECK_EQ(b.read(b.context, bytes.data(), bytes.size()).status, KIRINO_OK);
  }
  CHECK_EQ(a.read(a.context, bytes.data(), bytes.size()).status, KIRINO_LIMIT);
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  CHECK_EQ(b.read(b.context, bytes.data(), bytes.size()).status, KIRINO_END);
  kirino_dvr_reader_release(slow.reader);
  kirino_dvr_reader_release(fast.reader);
  kirino_dvr_release(d);
}

void test_later_recording_source_failure_does_not_change_sealed_dvr_eof() {
  auto d = create(reader_limits(188 * 32, 0));
  Stream s;
  initial(s);
  size_t at = 0;
  append(d, s, at);
  auto pos = d->ts_index()->position(d->ts_index()->points().back());
  KirinoDVRWindowResult w{};
  CHECK_EQ(dvr_test::enter_window(d, &pos, &w, nullptr), KIRINO_OK);
  KirinoDVRReaderResult out{};
  CHECK_EQ(kirino_dvr_reader_create(d, &pos, &out, nullptr), KIRINO_OK);
  CHECK(out.reader);
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_FAILED, nullptr), KIRINO_OK);
  auto src = kirino_dvr_reader_source(out.reader);
  Bytes data(20000);
  CHECK_EQ(src.read(src.context, data.data(), data.size()).status, KIRINO_OK);
  CHECK_EQ(src.read(src.context, data.data(), data.size()).status, KIRINO_END);
  kirino_dvr_reader_release(out.reader);
  kirino_dvr_release(d);
}

int main() {
  try {
    test_fixed_window_preserves_past_and_counts_existing_lookahead();
    test_reader_tail_wait_finish_cancel();
    test_reader_admission_rechecks_identity_and_eviction();
    test_zero_future_seals_at_presented_pes_end();
    test_reader_continues_across_version_only_pmt_update();
    test_reader_never_crosses_timeline_boundary();
    test_owner_cancel_stops_reader_with_pending_bytes();
    test_reader_limit_and_retained_source_lifetime();
    test_bootstrap_before_epoch_boundary_is_not_admitted();
    test_zero_capacity_returns_disabled();
    test_slow_reader_fails_without_stopping_other_consumers();
    test_later_recording_source_failure_does_not_change_sealed_dvr_eof();
    std::cout << "dvr_reader: 12 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
