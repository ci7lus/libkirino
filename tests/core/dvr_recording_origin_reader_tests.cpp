// SPDX-License-Identifier: MPL-2.0
#include "dvr/reader.hpp"
#include "dvr/transport_index.hpp"
#include "dvr_writer_fixture.hpp"
#include "timing/clock_map.hpp"
#include <iostream>
#include <kirino/recording.h>
using namespace dvr_test;

namespace {
using Reader = std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)>;
using Origin = std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)>;
using Publication =
    std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)>;

KirinoRecordingOriginView origin(KirinoAnalysis *a) {
  KirinoRecordingOriginView out{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a, &out), KIRINO_OK);
  return out;
}

Origin retained_origin(KirinoAnalysis *a) {
  KirinoRecordingOrigin *out = nullptr;
  CHECK_EQ(kirino_analysis_recording_origin(a, &out), KIRINO_OK);
  return {out, kirino_recording_origin_release};
}

Publication publication(KirinoAnalysis *a) {
  KirinoClockPublication *out = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(a, &out), KIRINO_OK);
  return {out, kirino_clock_publication_release};
}

void same_time(KirinoTime a, KirinoTime b) {
  CHECK_EQ(a.valid, b.valid);
  CHECK_EQ(a.value, b.value);
  CHECK_EQ(a.timescale, b.timescale);
  CHECK_EQ(a.epoch, b.epoch);
}

void same_origin(const KirinoRecordingOriginView &a, const KirinoRecordingOriginView &b) {
  CHECK_EQ(a.source.value, b.source.value);
  CHECK_EQ(a.service.value, b.service.value);
  CHECK_EQ(a.revision, b.revision);
  CHECK_EQ(a.origin_identity, b.origin_identity);
  CHECK_EQ(a.continuity_identity, b.continuity_identity);
  CHECK_EQ(a.head_coverage, b.head_coverage);
  CHECK_EQ(a.state, b.state);
  CHECK_EQ(a.reason, b.reason);
  CHECK_EQ(a.precision, b.precision);
  CHECK_EQ(a.reliability, b.reliability);
  CHECK_EQ(a.first_anchor_offset, b.first_anchor_offset);
  CHECK_EQ(a.has_anchor, b.has_anchor);
  CHECK_EQ(a.transport.kind, b.transport.kind);
  CHECK_EQ(a.transport.value.ts.service_id, b.transport.value.ts.service_id);
  CHECK_EQ(a.transport.value.ts.transport_stream_id, b.transport.value.ts.transport_stream_id);
  same_time(a.media_origin, b.media_origin);
  same_time(a.estimated_utc, b.estimated_utc);
  same_time(a.lower_utc, b.lower_utc);
  same_time(a.upper_utc, b.upper_utc);
  same_time(a.anchor_resolution, b.anchor_resolution);
}

struct Fixture {
  std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)> d{nullptr, kirino_dvr_release};
  Stream stream;
  size_t fed = 0;
  Reader reader{nullptr, kirino_dvr_reader_release};
  KirinoDVRClockBinding clock{};

  explicit Fixture() {
    auto limits = write_limits();
    KirinoDVR *raw = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &raw, nullptr), KIRINO_OK);
    d.reset(raw);
    for (unsigned n = 0; n < 3; ++n)
      stream.add(0x1fff, {});
    stream.headers();
    stream.pcr(900000);
    stream.pes(904500, mpeg2());
    stream.pcr(909000);
    stream.pes(913500, mpeg2());
    stream.pcr(918000);
    feed();
    CHECK(!d->ts_index()->points().empty());
    auto position = d->ts_index()->position(d->ts_index()->points().front());
    KirinoDVRReaderResult result{};
    CHECK_EQ(kirino_dvr_reader_create(d.get(), &position, &result, nullptr), KIRINO_OK);
    CHECK(result.reader);
    reader.reset(result.reader);
    clock = result.clock;
    CHECK_GT(clock.bootstrap_begin, 0u);
  }

  void feed() {
    CHECK_EQ(kirino_dvr_feed(d.get(), stream.bytes.data() + fed, stream.bytes.size() - fed, fed,
                             nullptr),
             KIRINO_OK);
    fed = stream.bytes.size();
  }

  si_test::Analysis consumer(std::optional<KirinoDVRClockBinding> seed = {}, bool bound = true) {
    KirinoAnalysisConfig config{};
    config.identity = kirino_dvr_identity(d.get());
    config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
    config.mode = KIRINO_ANALYSIS_CONTINUOUS;
    config.observe_clock = true;
    auto a = si_test::analysis(&config);
    if (bound)
      CHECK(a->ts()->clocks->seed_dvr(seed.value_or(clock)));
    CHECK_EQ(kirino_analysis_begin_epoch(a.get(), clock.bootstrap_begin, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_analysis_feed(a.get(), stream.bytes.data() + clock.bootstrap_begin,
                                  fed - clock.bootstrap_begin, clock.bootstrap_begin),
             KIRINO_OK);
    a->ts()->pump(true);
    return a;
  }

  void late_utc() {
    stream.utc();
    stream.pcr(927000);
    feed();
  }
};

void test_late_owner_origin_updates_only_effective_view() {
  Fixture f;
  auto a = f.consumer();
  auto before = origin(a.get());
  CHECK_EQ(before.reason, KIRINO_RECORDING_REASON_HEAD_MISSING);
  CHECK(!before.head_coverage);
  CHECK(!before.estimated_utc.valid);
  auto unbound = f.consumer({}, false);
  auto unbound_before = origin(unbound.get());
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), unbound.get()), KIRINO_AGAIN);
  same_origin(unbound_before, origin(unbound.get()));
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()), KIRINO_OK);
  auto pending = origin(a.get());
  CHECK(pending.head_coverage);
  CHECK(pending.media_origin.valid);
  CHECK(!pending.estimated_utc.valid);
  auto pending_origin = retained_origin(a.get());
  auto raw_before = a->ts()->recording_origin.view();
  auto clocks_before = clock_test::snapshot_clock(a.get());
  auto &old_clock = *kirino_clock_snapshot_view(clocks_before.get());
  CHECK_GT(old_clock.point_count, 0u);
  KirinoAnalysisProgress progress_before{};
  CHECK_EQ(kirino_analysis_progress(a.get(), &progress_before), KIRINO_OK);
  auto cursor = f.reader->cursor;
  auto mapping_revision = a->ts()->summary.clock_mapping_revision;
  f.late_utc();
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()), KIRINO_OK);
  auto after = origin(a.get());
  CHECK(after.head_coverage);
  CHECK(after.media_origin.valid);
  CHECK(after.estimated_utc.valid);
  CHECK_EQ(after.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(after.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK(after.revision > pending.revision);
  CHECK_EQ(f.reader->cursor, cursor);
  CHECK(a->ts()->summary.clock_mapping_revision > mapping_revision);
  CHECK(!kirino_recording_origin_view(pending_origin.get())->estimated_utc.valid);
  same_origin(raw_before, a->ts()->recording_origin.view());
  KirinoAnalysisProgress progress_after{};
  CHECK_EQ(kirino_analysis_progress(a.get(), &progress_after), KIRINO_OK);
  CHECK_EQ(progress_before.input_bytes, progress_after.input_bytes);
  CHECK_EQ(progress_before.next_offset, progress_after.next_offset);
  CHECK_EQ(progress_before.sequence, progress_after.sequence);
  CHECK_EQ(progress_before.clock_observed_offset, progress_after.clock_observed_offset);
  CHECK_EQ(progress_before.clock_observation_sequence, progress_after.clock_observation_sequence);
  auto clocks_after = clock_test::snapshot_clock(a.get());
  auto &new_clock = *kirino_clock_snapshot_view(clocks_after.get());
  CHECK_EQ(old_clock.point_count, new_clock.point_count);
  CHECK_EQ(old_clock.interval_count, new_clock.interval_count);
  for (size_t n = 0; n < old_clock.point_count; ++n) {
    same_time(old_clock.points[n].stamp.time, new_clock.points[n].stamp.time);
    CHECK_EQ(old_clock.points[n].physical_offset, new_clock.points[n].physical_offset);
    CHECK_EQ(old_clock.points[n].interval_id, new_clock.points[n].interval_id);
  }
  same_origin(after, new_clock.recording_origin);
  auto published = publication(a.get());
  same_origin(after, *kirino_clock_publication_recording_origin(published.get()));
  auto retained = retained_origin(a.get());
  same_origin(after, *kirino_recording_origin_view(retained.get()));
  auto unchanged_mapping = a->ts()->summary.clock_mapping_revision;
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()), KIRINO_OK);
  CHECK_EQ(a->ts()->summary.clock_mapping_revision, unchanged_mapping);
  same_origin(after, origin(a.get()));
  auto repeated = retained_origin(a.get());
  CHECK_EQ(retained.get(), repeated.get());
  auto publication_repeated = publication(a.get());
  CHECK_EQ(published.get(), publication_repeated.get());
}

void test_import_rejects_foreign_source_service_and_reader_timeline() {
  Fixture f;
  f.late_utc();
  auto foreign = clock_test::analysis_clock();
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), foreign.get()),
           KIRINO_SOURCE_CHANGED);
  KirinoAnalysisConfig config{};
  config.identity = kirino_dvr_identity(f.d.get());
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 101}};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.observe_clock = true;
  auto other_service = si_test::analysis(&config);
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), other_service.get()),
           KIRINO_SOURCE_CHANGED);
  auto wrong_clock = f.clock;
  ++wrong_clock.timeline_epoch;
  auto wrong_timeline = f.consumer(wrong_clock);
  auto before = origin(wrong_timeline.get());
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), wrong_timeline.get()),
           KIRINO_SOURCE_CHANGED);
  same_origin(before, origin(wrong_timeline.get()));
}

void test_imported_origin_survives_owner_clear_but_refresh_is_rejected() {
  Fixture f;
  auto a = f.consumer();
  f.late_utc();
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()), KIRINO_OK);
  auto before = origin(a.get());
  auto retained = retained_origin(a.get());
  auto published = publication(a.get());
  CHECK_EQ(kirino_dvr_clear(f.d.get(), true, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()),
           KIRINO_SOURCE_CHANGED);
  same_origin(before, origin(a.get()));
  same_origin(before, *kirino_recording_origin_view(retained.get()));
  same_origin(before, *kirino_clock_publication_recording_origin(published.get()));
}

void test_rewind_keeps_origin_only_while_dvr_binding_survives() {
  Fixture f;
  auto a = f.consumer();
  f.late_utc();
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()), KIRINO_OK);
  auto imported = origin(a.get());
  CHECK(imported.head_coverage);
  CHECK(imported.estimated_utc.valid);
  auto retained = retained_origin(a.get());
  auto old_publication = publication(a.get());
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), f.clock.bootstrap_begin, nullptr), KIRINO_OK);
  CHECK(a->ts()->clocks->has_dvr_binding());
  auto rewound = origin(a.get());
  CHECK(rewound.head_coverage);
  same_time(imported.estimated_utc, rewound.estimated_utc);
  same_time(imported.media_origin, rewound.media_origin);
  CHECK_EQ(imported.origin_identity, rewound.origin_identity);
  auto rewound_publication = publication(a.get());
  same_origin(rewound, *kirino_clock_publication_recording_origin(rewound_publication.get()));
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), f.clock.bootstrap_begin + 188, nullptr), KIRINO_OK);
  CHECK(!a->ts()->clocks->has_dvr_binding());
  auto lost = origin(a.get());
  CHECK(!lost.head_coverage);
  CHECK(!lost.estimated_utc.valid);
  same_origin(lost, a->ts()->recording_origin.view());
  auto lost_publication = publication(a.get());
  same_origin(lost, *kirino_clock_publication_recording_origin(lost_publication.get()));
  auto lost_snapshot = clock_test::snapshot_clock(a.get());
  same_origin(lost, kirino_clock_snapshot_view(lost_snapshot.get())->recording_origin);
  same_origin(imported, *kirino_recording_origin_view(retained.get()));
  same_origin(imported, *kirino_clock_publication_recording_origin(old_publication.get()));
}

void test_service_reselection_invalidates_imported_origin() {
  Fixture f;
  auto a = f.consumer();
  f.late_utc();
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()), KIRINO_OK);
  CHECK(origin(a.get()).estimated_utc.valid);
  a->ts()->clocks->select(101);
  auto lost = origin(a.get());
  CHECK(!lost.head_coverage);
  CHECK(!lost.estimated_utc.valid);
  same_origin(lost, a->ts()->recording_origin.view());
  auto lost_publication = publication(a.get());
  same_origin(lost, *kirino_clock_publication_recording_origin(lost_publication.get()));
  CHECK_EQ(kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get()),
           KIRINO_SOURCE_CHANGED);
  same_origin(lost, origin(a.get()));
}

void test_aborted_and_unsupported_reader_scopes_do_not_import() {
  Fixture f;
  auto a = f.consumer();
  f.late_utc();
  auto before = origin(a.get());
  auto state = f.reader->state;
  f.reader->state = KirinoDVRReader::State::aborted;
  auto status = kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get());
  f.reader->state = state;
  CHECK_EQ(status, KIRINO_CANCELLED);
  same_origin(before, origin(a.get()));
  for (auto kind : {KIRINO_DVR_RAW_HTTP, KIRINO_DVR_NORMALIZED_TLV}) {
    auto coordinate = f.reader->clock.coordinate_kind;
    f.reader->clock.coordinate_kind = kind;
    status = kirino_dvr_reader_update_recording_origin(f.reader.get(), a.get());
    f.reader->clock.coordinate_kind = coordinate;
    CHECK_EQ(status, KIRINO_UNSUPPORTED);
    same_origin(before, origin(a.get()));
  }
}
} // namespace

int main() {
  try {
    test_late_owner_origin_updates_only_effective_view();
    test_import_rejects_foreign_source_service_and_reader_timeline();
    test_imported_origin_survives_owner_clear_but_refresh_is_rejected();
    test_aborted_and_unsupported_reader_scopes_do_not_import();
    test_rewind_keeps_origin_only_while_dvr_binding_survives();
    test_service_reselection_invalidates_imported_origin();
    std::cout << "dvr_recording_origin_reader: 6 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
