// SPDX-License-Identifier: MPL-2.0
#include "clock_fixture.hpp"
#include <kirino/recording.h>
using namespace clock_test;
using Origin = std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)>;

static Origin publication(KirinoAnalysis *a) {
  KirinoRecordingOrigin *p = nullptr;
  CHECK_EQ(kirino_analysis_recording_origin(a, &p), KIRINO_OK);
  return {p, kirino_recording_origin_release};
}

static void query_unobserved_is_owned_and_has_no_io() {
  auto a = analysis_clock();
  KirinoAnalysisProgress before{}, after{};
  kirino_analysis_progress(a.get(), &before);
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &v), KIRINO_OK);
  CHECK_EQ(v.state, KIRINO_RECORDING_ORIGIN_UNOBSERVED);
  CHECK(!v.media_origin.valid && !v.estimated_utc.valid);
  auto p = publication(a.get());
  auto repeated = publication(a.get());
  CHECK_EQ(p.get(), repeated.get());
  kirino_analysis_progress(a.get(), &after);
  CHECK_EQ(before.input_bytes, after.input_bytes);
  CHECK_EQ(before.sequence, after.sequence);
  auto source = v.source.value;
  a.reset();
  CHECK_EQ(kirino_recording_origin_view(p.get())->source.value, source);
}

static void seed_rejects_foreign_source_service_and_feed_started() {
  auto producer = analysis_clock();
  auto p = publication(producer.get());
  auto foreign = analysis_clock();
  CHECK_EQ(kirino_analysis_seed_recording_origin(foreign.get(), p.get()), KIRINO_SOURCE_CHANGED);
  KirinoAnalysisConfig c{};
  c.service_id = 101;
  c.identity = kirino_analysis_identity(producer.get());
  auto different_service = analysis(&c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(different_service.get(), p.get()),
           KIRINO_INVALID_DATA);
  c.service_id = 100;
  auto consumer = analysis(&c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_OK);
  Stream s;
  s.headers();
  feed(consumer.get(), s);
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_INVALID_DATA);
  producer.reset();
  CHECK_EQ(kirino_recording_origin_view(p.get())->ts_service_id, 100);
}

static void shared_publication_budget() {
  KirinoAnalysisConfig c{};
  c.service_id = 100;
  c.max_snapshots = 1;
  auto a = analysis(&c);
  auto p = publication(a.get());
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a.get(), 0, &si), KIRINO_LIMIT);
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a.get(), &v), KIRINO_OK);
  CHECK_EQ(v.source.value, kirino_recording_origin_view(p.get())->source.value);
}

int main() {
  query_unobserved_is_owned_and_has_no_io();
  seed_rejects_foreign_source_service_and_feed_started();
  shared_publication_budget();
}
