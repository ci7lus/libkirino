// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "timing/seek_rate.hpp"
#include <iostream>
#include <limits>
using namespace kirino::timing;

static SeekRateObservation point(int64_t us, int64_t offset, bool dts = true) {
  SeekRateScope scope{{{1}, 2}, 3, 4, {{1}, 5}, 6};
  return {
      scope, dts ? KirinoTime{us, 1000000, 3, true} : KirinoTime{}, {us, 1000000, 3, true}, offset};
}

static SeekRateObserver ready() {
  SeekRateObserver o;
  o.observe(point(0, 100));
  o.observe(point(1000000, 1000100));
  CHECK(o.snapshot().value);
  return o;
}

static void measured_rate_and_anchor() {
  SeekRateObserver o;
  o.observe(point(0, 100));
  CHECK(!o.snapshot().value);
  o.observe(point(1000000, 1000100));
  auto s = o.snapshot();
  CHECK(s.value);
  CHECK_EQ(s.value->byte_delta, 1000000u);
  CHECK_EQ(s.value->interval_us, 1000000u);
  CHECK(s.value->anchor);
  CHECK_EQ(s.value->anchor->pts.value, 1000000);
  CHECK_EQ(s.value->anchor->physical_offset, 1000100);
  auto reordered = point(2000000, 2000100);
  reordered.pts.value = 500000;
  o.observe(reordered);
  CHECK_EQ(o.snapshot().value->interval_us, 2000000u);
  CHECK_EQ(o.snapshot().value->anchor->pts.value, 500000);
}

static void basis_and_scope_reset() {
  for (unsigned kind = 0; kind < 7; ++kind) {
    auto o = ready();
    auto p = point(2000000, 2000100);
    switch (kind) {
    case 0:
      ++p.scope.observation.source.value;
      break;
    case 1:
      ++p.scope.observation.acquisition_epoch;
      break;
    case 2:
      ++p.scope.native_epoch;
      p.dts.epoch = p.pts.epoch = p.scope.native_epoch;
      break;
    case 3:
      ++p.scope.service_id;
      break;
    case 4:
      ++p.scope.track.value;
      break;
    case 5:
      ++p.scope.media_revision;
      break;
    case 6:
      p.dts = {};
      break;
    }
    const auto revision = o.snapshot().revision;
    o.observe(p);
    CHECK(!o.snapshot().value);
    CHECK(o.snapshot().revision > revision);
  }
  SeekRateObserver pts;
  pts.observe(point(0, 0, false));
  pts.observe(point(1000000, 1000000, false));
  CHECK(pts.snapshot().value);
  pts.observe(point(2000000, 2000000));
  CHECK(!pts.snapshot().value);
}

static void minimum_span_and_admission() {
  SeekRateObserver o;
  o.observe(point(0, 0));
  o.observe(point(500000, 262144));
  CHECK(!o.snapshot().value);
  o.observe(point(1000000, 524288));
  CHECK_EQ(o.snapshot().value->byte_delta, 524288u);
  CHECK_EQ(o.snapshot().value->interval_us, 1000000u);
  auto s = o.snapshot();
  o.observe(point(1000000, 524288));
  CHECK_EQ(o.snapshot().revision, s.revision);
  o.observe(point(1000100, 524300));
  CHECK_EQ(o.snapshot().revision, s.revision);
}

static void regressions_and_invalid_data() {
  for (bool physical : {false, true}) {
    auto o = ready();
    const auto old = o.snapshot().revision;
    o.observe(point(physical ? 2000000 : -1000000, physical ? 99 : 2000100));
    CHECK(!o.snapshot().value);
    CHECK(o.snapshot().revision > old);
  }
  auto o = ready();
  const auto old = o.snapshot().revision;
  o.observe(point(2000000, -1));
  auto bad = point(2000000, 2000100);
  bad.dts.timescale = bad.pts.timescale = 0;
  o.observe(bad);
  bad.dts = bad.pts = {INT64_MAX, 1, 3, true};
  o.observe(bad);
  CHECK_EQ(o.snapshot().revision, old);
  CHECK(o.snapshot().value);
  auto repeated_time = ready();
  repeated_time.observe(point(1000000, 2000100));
  repeated_time.observe(point(2000000, 1500100));
  CHECK(!repeated_time.snapshot().value);
  auto repeated_offset = ready();
  repeated_offset.observe(point(2000000, 1000100));
  repeated_offset.observe(point(1500000, 2000100));
  CHECK(!repeated_offset.snapshot().value);
  SeekRateObserver signed_time;
  signed_time.observe(point(-2000000, 0));
  signed_time.observe(point(-1000000, 1000));
  CHECK_EQ(signed_time.snapshot().value->byte_delta, 1000u);
  CHECK_EQ(signed_time.snapshot().value->interval_us, 1000000u);
}

static void bounded_history() {
  auto o = ready();
  o.observe(point(62000000, 2000100));
  CHECK(!o.snapshot().value);
  o.observe(point(63000000, 2002100));
  CHECK_EQ(o.snapshot().value->byte_delta, 2000u);
  CHECK_EQ(o.snapshot().value->interval_us, 1000000u);
  SeekRateObserver dense;
  for (int64_t i = 0; i <= 200; ++i)
    dense.observe(point(i * 10000, i * i * 262144));
  CHECK_EQ(dense.snapshot().value->byte_delta, 9088794624ULL);
  CHECK_EQ(dense.snapshot().value->interval_us, 1270000u);
}

static void invalidation_without_new_sample() {
  auto o = ready();
  const auto old = o.snapshot();
  auto scope = old.scope;
  ++scope.media_revision;
  o.reset(scope);
  CHECK(!o.snapshot().value);
  CHECK(o.snapshot().revision > old.revision);
  const auto invalid = o.snapshot().revision;
  CHECK_EQ(o.snapshot().revision, invalid);
}

int main() {
  try {
    measured_rate_and_anchor();
    basis_and_scope_reset();
    minimum_span_and_admission();
    regressions_and_invalid_data();
    bounded_history();
    invalidation_without_new_sample();
    std::cout << "seek_rate: 6/6 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
