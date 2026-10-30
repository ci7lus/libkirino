// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "kirino/analysis.h"
#include "kirino/broadcast.h"
#include "kirino/recording.h"
#include "kirino/timing.h"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "si/si_internal.hpp"
#include <memory>
#include <string_view>

namespace {
using Analysis = std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)>;
using Snapshot = std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)>;

Analysis create(KirinoAnalysisConfig config = {}) {
  config.transport = KIRINO_TRANSPORT_MMT;
  KirinoAnalysis *p = nullptr;
  CHECK_EQ(kirino_analysis_create(&config, &p), KIRINO_OK);
  return {p, kirino_analysis_destroy};
}

Snapshot snapshot(KirinoAnalysis *a) {
  KirinoSISnapshot *p = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a, 0, &p), KIRINO_OK);
  return {p, kirino_si_snapshot_release};
}

std::vector<uint8_t> recording() {
  auto wire = mmt_fixture::discovery_stream();
  uint32_t sequence = 2;
  auto append = [&](std::vector<uint8_t> message) {
    mmt_information_fixture::seal(message);
    auto packet = mmt_fixture::signalling_tlv(sequence++, 0, message, 0xff02);
    wire.insert(wire.end(), packet.begin(), packet.end());
    const auto boundary = mmt_fixture::tlv(0xff, {0xff, 0xff});
    wire.insert(wire.end(), boundary.begin(), boundary.end());
  };
  auto present = mmt_fixture::mh_eit_message();
  present[12] = present[17] = 1;
  append(present);
  auto following = present;
  following[11] = 1;
  following.resize(5 + 14 + 4);
  append(following);
  append(mmt_fixture::mh_sdt_message());
  append(mmt_fixture::mh_tot_message());
  return wire;
}

void feed(KirinoAnalysis *a, const std::vector<uint8_t> &wire, uint64_t offset = 0) {
  CHECK_EQ(kirino_analysis_feed(a, wire.data(), wire.size(), offset), KIRINO_OK);
}

void typed_publication_survives_input_and_analysis() {
  auto analysis = create();
  auto wire = recording();
  feed(analysis.get(), wire);
  CHECK_EQ(kirino_analysis_finish(analysis.get()), KIRINO_OK);
  auto owner = snapshot(analysis.get());
  analysis.reset();
  wire.clear();
  wire.shrink_to_fit();
  const auto &view = *kirino_si_snapshot_view(owner.get());
  CHECK_EQ(view.service_count, 1u);
  CHECK_EQ(view.services[0].transport.kind, KIRINO_TRANSPORT_MMT);
  CHECK_EQ(view.services[0].component_count, 3u);
  CHECK(view.services[0].id.value);
  CHECK_EQ(view.services[0].id.source.value, view.acquisition.observation.source.value);
  CHECK(view.services[0].transport.value.mmt.package_id.size);
  CHECK_EQ(view.event_count, 1u);
  CHECK_EQ(view.program_count, 2u);
  CHECK_EQ(view.service_details_count, 1u);
  CHECK_EQ(view.events[0].subject.kind, KIRINO_TRANSPORT_MMT);
  CHECK(view.events[0].subject.actual);
  CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_UNRESOLVED);
  CHECK_EQ(view.service_details[0].association.state, KIRINO_SI_ASSOCIATION_UNRESOLVED);
  const auto &title = view.events[0].details.mmt.title;
  CHECK_EQ(title.encoding, KIRINO_SI_TEXT_UTF8);
  CHECK(title.complete);
  CHECK_EQ(std::string_view(title.utf8, title.utf8_size), "録画された番組");
  CHECK_EQ(title.raw_size, title.utf8_size);
  CHECK_EQ(view.acquisition.inventory.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(view.acquisition.components.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(view.raw_sections.state, KIRINO_ACQUISITION_UNSUPPORTED);
  CHECK_EQ(view.section_count, 0u);
  CHECK_EQ(view.table_count, 0u);
  CHECK_EQ(view.events[0].details.mmt.raw_descriptors.state, KIRINO_ACQUISITION_UNSUPPORTED);
  CHECK_EQ(view.events[0].details.mmt.fragment_structure.state, KIRINO_ACQUISITION_UNSUPPORTED);
  CHECK(view.broadcast_time.valid);
  CHECK_EQ(view.broadcast_time.epoch, 0u);
  CHECK(view.events[0].start_time.valid);
  CHECK(view.events[0].duration.valid);
  CHECK_EQ(view.acquisition.clock_mapping.state, KIRINO_ACQUISITION_UNOBSERVED);
  CHECK(!view.services[0].components[0].has_observed_offset);
  CHECK(view.finished);
  CHECK_EQ(view.terminal_status, KIRINO_OK);
}

void snapshots_share_views_and_copy_quota_outlives_producer() {
  auto analysis = create();
  auto wire = recording();
  feed(analysis.get(), wire);
  auto first = snapshot(analysis.get()), second = snapshot(analysis.get());
  const auto &a = *kirino_si_snapshot_view(first.get());
  const auto &b = *kirino_si_snapshot_view(second.get());
  CHECK(a.events == b.events);
  CHECK(a.services == b.services);
  CHECK(a.events[0].details.mmt.title.raw == b.events[0].details.mmt.title.raw);
  const auto available = kirino_si_available_copied_bytes(first.get());
  CHECK(available > 4096u);
  KirinoInformationBytes *copy = nullptr;
  CHECK_EQ(kirino_si_reserve_copied_bytes(first.get(), available + 1, &copy), KIRINO_LIMIT);
  CHECK(!copy);
  CHECK_EQ(kirino_si_reserve_copied_bytes(first.get(), 4096, &copy), KIRINO_OK);
  CHECK(kirino_si_available_copied_bytes(second.get()) < available);
  const auto budget = analysis->budget();
  analysis.reset();
  first.reset();
  second.reset();
  CHECK(budget->retained->usage().bytes);
  kirino_information_bytes_release(copy);
  CHECK_EQ(budget->retained->usage().bytes, 0u);
}

void epochs_retire_authority_without_invalidating_old_snapshot() {
  KirinoAnalysisConfig c{};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto analysis = create(c);
  const auto wire = recording();
  feed(analysis.get(), wire);
  auto old = snapshot(analysis.get());
  const auto observation = kirino_si_snapshot_view(old.get())->acquisition.observation;
  CHECK_EQ(kirino_analysis_feed(analysis.get(), wire.data(), 1, wire.size() + 1),
           KIRINO_INVALID_DATA);
  KirinoObservationID next{};
  CHECK_EQ(kirino_analysis_begin_epoch(analysis.get(), 500, &next), KIRINO_OK);
  CHECK_EQ(next.source.value, observation.source.value);
  CHECK(next.acquisition_epoch > observation.acquisition_epoch);
  auto empty = snapshot(analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(empty.get())->service_count, 0u);
  feed(analysis.get(), wire, 500);
  auto current = snapshot(analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(current.get())->service_count, 1u);
  CHECK_EQ(kirino_si_snapshot_view(old.get())->event_count, 1u);
  CHECK_EQ(kirino_si_snapshot_view(old.get())->acquisition.observation.acquisition_epoch,
           observation.acquisition_epoch);
}

void finite_input_and_snapshot_limits_are_explicit() {
  const auto wire = recording();
  KirinoAnalysisConfig c{};
  c.max_input_bytes = wire.size();
  c.max_snapshots = 1;
  auto analysis = create(c);
  feed(analysis.get(), wire);
  auto first = snapshot(analysis.get());
  KirinoSISnapshot *out = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(analysis.get(), 0, &out), KIRINO_LIMIT);
  CHECK(!out);
  first.reset();
  CHECK_EQ(kirino_analysis_feed(analysis.get(), wire.data(), 1, wire.size()), KIRINO_LIMIT);
  KirinoAnalysisProgress p{};
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &p), KIRINO_OK);
  CHECK_EQ(p.input_bytes, wire.size());
  CHECK_EQ(p.next_offset, wire.size());
  auto terminal = snapshot(analysis.get());
  CHECK(kirino_si_snapshot_view(terminal.get())->finished);
  CHECK_EQ(kirino_si_snapshot_view(terminal.get())->terminal_status, KIRINO_LIMIT);
  CHECK_EQ(kirino_si_snapshot_view(terminal.get())->event_count, 1u);
}

void inventory_without_mpt_does_not_become_stale_components() {
  const auto wire =
      mmt_package_fixture::wire(1, mmt_package_fixture::package_list(1, {{101, 0x8000}}));
  KirinoAnalysisConfig c{};
  c.max_input_bytes = wire.size();
  auto analysis = create(c);
  feed(analysis.get(), wire);
  auto before = snapshot(analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(before.get())->acquisition.inventory.state,
           KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(kirino_si_snapshot_view(before.get())->acquisition.components.state,
           KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(kirino_analysis_feed(analysis.get(), wire.data(), 1, wire.size()), KIRINO_LIMIT);
  auto after = snapshot(analysis.get());
  const auto state = kirino_si_snapshot_view(after.get())->acquisition.components;
  CHECK_EQ(state.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK(state.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
}

void component_tag_requires_evidence_and_keeps_all_sixteen_bits() {
  for (const bool declared : {false, true}) {
    std::vector<uint8_t> descriptors;
    if (declared)
      mmt_fixture::descriptor(descriptors, 0x8011, {0x12, 0x30});
    std::vector<uint8_t> body{0xfc, 2, 0, 101, 0, 0, 1};
    mmt_fixture::asset(body, 0xf300, "hev1", descriptors);
    std::vector<uint8_t> table{0x20, 1};
    mmt_fixture::append_u16(table, body.size());
    table.insert(table.end(), body.begin(), body.end());
    const auto wire = mmt_package_fixture::wire(1, mmt_package_fixture::pa(table), 0x8000);
    auto analysis = create();
    feed(analysis.get(), wire);
    auto result = snapshot(analysis.get());
    const auto &v = *kirino_si_snapshot_view(result.get());
    CHECK_EQ(v.service_count, 1u);
    CHECK_EQ(v.services[0].component_count, 1u);
    const auto &component = v.services[0].components[0];
    CHECK_EQ(component.has_component_tag, declared);
    if (declared)
      CHECK_EQ(component.component_tag, 0x1230u);
  }
}

void continuous_pressure_drops_input_and_reacquires_without_blocking_reads() {
  KirinoAnalysisConfig c{};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto analysis = create(c);
  const auto initial = recording();
  feed(analysis.get(), initial);
  auto old = snapshot(analysis.get());
  const auto observation = kirino_si_snapshot_view(old.get())->acquisition.observation;
  const auto budget = analysis->budget();
  uint64_t offset = initial.size();
  {
    kirino::storage::RetainedLease pressure(budget->retained, budget->retained->available());
    const auto update = mmt_package_fixture::wire(100, mmt_package_fixture::video_mpt(102), 0x8000);
    feed(analysis.get(), update, offset);
    offset += update.size();
    KirinoAcquisitionSummary state{};
    CHECK_EQ(kirino_analysis_query(analysis.get(), &state), KIRINO_OK);
    CHECK(!state.finished);
    CHECK_EQ(state.terminal_status, KIRINO_OK);
    CHECK_EQ(state.inventory.state, KIRINO_ACQUISITION_STALE);
    CHECK(state.inventory.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
    feed(analysis.get(), initial, offset);
    offset += initial.size();
  }
  feed(analysis.get(), initial, offset);
  offset += initial.size();
  auto current = snapshot(analysis.get());
  const auto &v = *kirino_si_snapshot_view(current.get());
  CHECK(v.acquisition.observation.acquisition_epoch > observation.acquisition_epoch);
  CHECK_EQ(v.acquisition.inventory.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(v.event_count, 1u);
  CHECK_EQ(kirino_si_snapshot_view(old.get())->event_count, 1u);
  KirinoAnalysisProgress progress{};
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &progress), KIRINO_OK);
  CHECK_EQ(progress.input_bytes, offset);
  CHECK_EQ(progress.next_offset, offset);
  CHECK(progress.discarded_input_bytes >= initial.size());
}

void eof_during_continuous_reacquisition_preserves_stale_publication() {
  KirinoAnalysisConfig c{};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto analysis = create(c);
  const auto initial = recording();
  feed(analysis.get(), initial);
  const auto budget = analysis->budget();
  {
    kirino::storage::RetainedLease pressure(budget->retained, budget->retained->available());
    const auto update = mmt_package_fixture::wire(100, mmt_package_fixture::video_mpt(102), 0x8000);
    feed(analysis.get(), update, initial.size());
  }
  CHECK_EQ(kirino_analysis_finish(analysis.get()), KIRINO_OK);
  auto result = snapshot(analysis.get());
  const auto &v = *kirino_si_snapshot_view(result.get());
  CHECK(v.finished);
  CHECK_EQ(v.terminal_status, KIRINO_OK);
  CHECK_EQ(v.acquisition.components.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(v.programs[0].acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(v.event_count, 1u);
}

void incompatible_requests_do_not_dereference_ts_state() {
  auto analysis = create();
  KirinoSISnapshot *raw = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(analysis.get(), KIRINO_SNAPSHOT_RAW, &raw), KIRINO_UNSUPPORTED);
  CHECK(!raw);
  KirinoRecordingOrigin *origin = nullptr;
  CHECK_EQ(kirino_analysis_recording_origin(analysis.get(), &origin), KIRINO_UNSUPPORTED);
  CHECK(!origin);
  KirinoRecordingOriginView origin_view{};
  CHECK_EQ(kirino_analysis_query_recording_origin(analysis.get(), &origin_view),
           KIRINO_UNSUPPORTED);
  KirinoClockSnapshot *clock = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(analysis.get(), &clock), KIRINO_UNSUPPORTED);
  CHECK(!clock);
  KirinoClockPublication *publication = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &publication), KIRINO_UNSUPPORTED);
  CHECK(!publication);
  CHECK_EQ(kirino_analysis_set_broadcast(analysis.get(), nullptr, nullptr), KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino_analysis_begin_epoch(analysis.get(), 0, nullptr), KIRINO_UNSUPPORTED);
  KirinoAnalysisConfig c{};
  c.transport = KIRINO_TRANSPORT_MMT;
  c.service_id = 101;
  KirinoAnalysis *out = nullptr;
  CHECK_EQ(kirino_analysis_create(&c, &out), KIRINO_INVALID_DATA);
  CHECK(!out);
  c.service_id = 0;
  c.max_retained_bytes = 128;
  CHECK_EQ(kirino_analysis_create(&c, &out), KIRINO_LIMIT);
  CHECK(!out);
}
} // namespace

int main() {
  typed_publication_survives_input_and_analysis();
  snapshots_share_views_and_copy_quota_outlives_producer();
  epochs_retire_authority_without_invalidating_old_snapshot();
  finite_input_and_snapshot_limits_are_explicit();
  component_tag_requires_evidence_and_keeps_all_sixteen_bits();
  inventory_without_mpt_does_not_become_stale_components();
  continuous_pressure_drops_input_and_reacquires_without_blocking_reads();
  eof_during_continuous_reacquisition_preserves_stale_publication();
  incompatible_requests_do_not_dereference_ts_state();
}
