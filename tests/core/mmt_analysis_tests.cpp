// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "input_probe_fixture.hpp"
#include "kirino/analysis.h"
#include "kirino/analysis_runner.h"
#include "kirino/broadcast.h"
#include "kirino/recording.h"
#include "kirino/timing.h"
#include "mmt_evidence_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "si/si_internal.hpp"
#include <fstream>
#include <future>
#include <memory>
#include <string_view>
#include <thread>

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

std::vector<uint8_t> classified_recording() {
  auto bytes = input_test::tlv(
      3, input_test::compressed(
             1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_fixture::discovery_message())));
  input_test::append(bytes, recording());
  return bytes;
}

void feed(KirinoAnalysis *a, const std::vector<uint8_t> &wire, uint64_t offset = 0) {
  CHECK_EQ(kirino_analysis_feed(a, wire.data(), wire.size(), offset), KIRINO_OK);
}

struct RoutedInput {
  Analysis analysis = create();
  uint64_t offset = 0;
  uint32_t sequence = 1;

  void send(std::vector<uint8_t> message, uint16_t packet, uint16_t context = 1,
            uint8_t address = 1, uint8_t mode = 0x60) {
    if (!message.empty() && message[0] == 0x80)
      mmt_information_fixture::seal(message);
    auto bytes = mmt_evidence_fixture::compressed(
        context, mode, mmt_fixture::signalling_mmtp(sequence++, 0, message, packet), address);
    input_test::append(bytes, mmt_fixture::tlv(0xff, {0xff, 0xff}));
    feed(analysis.get(), bytes, offset);
    offset += bytes.size();
  }

  void program(bool following, uint16_t context = 1, uint8_t address = 1, uint8_t mode = 0x60) {
    auto present = mmt_fixture::mh_eit_message();
    present[12] = present[17] = 1;
    if (following) {
      present[11] = 1;
      present.resize(5 + 14 + 4);
    }
    send(present, 0xff02, context, address, mode);
  }

  void programs(uint16_t context = 1, uint8_t address = 1, uint8_t mode = 0x60) {
    program(false, context, address, mode);
    program(true, context, address, mode);
  }
};

void actual_scope_roster_and_current_mpt_bind_the_same_canonical_service() {
  RoutedInput input;
  input.send(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0);
  input.send(mmt_package_fixture::video_mpt(101), 0x8000);
  input.programs();
  auto events_only = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(events_only.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_BOUND);
  input.send(mmt_fixture::mh_sdt_message(), 0xff02);
  auto result = snapshot(input.analysis.get());
  const auto &view = *kirino_si_snapshot_view(result.get());
  CHECK_EQ(view.service_count, 1u);
  CHECK_EQ(view.event_count, 1u);
  CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(view.events[0].association.service.value, view.services[0].id.value);
  CHECK_EQ(view.service_details[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(view.programs[0].association.service.value, view.services[0].id.value);
  CHECK_EQ(view.events[0].subject.value.mmt.original_network_id, 4u);
  CHECK_EQ(view.events[0].subject.value.mmt.tlv_stream_id, 11u);
}

void late_header_and_rebind_require_fresh_roster_mpt_and_each_si_receipt() {
  RoutedInput input;
  const auto roster = mmt_package_fixture::package_list(1, {{101, 0x8000}});
  const auto mpt = mmt_package_fixture::video_mpt(101);
  input.send(roster, 0, 1, 1, 0x61);
  input.send(mpt, 0x8000, 1, 1, 0x61);
  input.programs(1, 1, 0x61);
  auto unknown = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(unknown.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.send({}, 0);
  input.send(mpt, 0x8000);
  auto no_roster = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(no_roster.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.send(roster, 0);
  auto no_si = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(no_si.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.program(false);
  auto partial = snapshot(input.analysis.get());
  const auto &partial_view = *kirino_si_snapshot_view(partial.get());
  CHECK_EQ(partial_view.programs[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(partial_view.programs[1].association.state, KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.program(true);
  auto bound = snapshot(input.analysis.get());
  const auto &before = *kirino_si_snapshot_view(bound.get());
  CHECK_EQ(before.programs[1].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  const auto id = before.services[0].id.value;
  input.send({}, 0, 1, 2);
  auto changed = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(changed.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  CHECK_EQ(kirino_si_snapshot_view(changed.get())->services[0].component_count, 0u);
  input.send(mpt, 0x8000, 1, 2);
  input.send(roster, 0, 1, 2);
  input.programs(1, 2);
  auto recovered = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(recovered.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(kirino_si_snapshot_view(recovered.get())->events[0].association.service.value, id);
  CHECK_EQ(before.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  CHECK_EQ(kirino_si_snapshot_view(unknown.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
}

void foreign_location_matches_advertised_fields_without_creating_a_source_context_service() {
  using namespace mmt_package_fixture;
  for (const uint8_t type : {1, 2}) {
    RoutedInput input;
    input.send(advertised_packages(1, {{{0, 101}, foreign_location(type, 2)}}), 0);
    input.send(video_mpt(101), 0x8000, 2, 2, type == 1 ? 0x20 : 0x60);
    input.programs();
    auto result = snapshot(input.analysis.get());
    const auto &view = *kirino_si_snapshot_view(result.get());
    CHECK_EQ(view.event_count, 1u);
    CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
    CHECK_EQ(view.service_count, 1u);
    CHECK_EQ(view.services[0].transport.value.mmt.context_id, 2u);
    CHECK_EQ(view.events[0].association.service.value, view.services[0].id.value);
    input.send({}, 0, 3, 2, type == 1 ? 0x20 : 0x60);
    auto ambiguous = snapshot(input.analysis.get());
    CHECK_EQ(kirino_si_snapshot_view(ambiguous.get())->events[0].association.state,
             KIRINO_SI_ASSOCIATION_AMBIGUOUS);
    CHECK(kirino_si_snapshot_view(ambiguous.get())->acquisition.typed_content_revision >
          view.acquisition.typed_content_revision);
    CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  }
}

void full_packages_with_the_same_lower_service_bits_are_ambiguous() {
  using namespace mmt_package_fixture;
  RoutedInput input;
  input.send(advertised_packages(1, {{{0, 101}, {0, 0x80, 0}}, {{7, 0, 101}, {0, 0x80, 1}}}), 0);
  input.send(full_package_video_mpt({0, 101}), 0x8000);
  input.programs();
  auto first_mpt = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(first_mpt.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_AMBIGUOUS);
  input.send(full_package_video_mpt({7, 0, 101}, 0xf301), 0x8001);
  auto result = snapshot(input.analysis.get());
  const auto &view = *kirino_si_snapshot_view(result.get());
  CHECK_EQ(view.service_count, 2u);
  CHECK_EQ(view.event_count, 1u);
  CHECK(view.services[0].id.value != view.services[1].id.value);
  CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_AMBIGUOUS);
  CHECK_EQ(view.events[0].association.service.value, 0u);
}

void other_tables_and_unrelated_actual_contexts_cannot_prove_a_roster_scope() {
  RoutedInput input;
  input.send(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0);
  input.send(mmt_package_fixture::video_mpt(101), 0x8000);
  auto other = mmt_fixture::mh_sdt_message();
  other[5] = 0xa0;
  input.send(other, 0xff02);
  input.programs(2, 2);
  auto unresolved = snapshot(input.analysis.get());
  const auto &view = *kirino_si_snapshot_view(unresolved.get());
  CHECK_EQ(view.service_details_count, 1u);
  CHECK(!view.service_details[0].subject.actual);
  CHECK_EQ(view.service_details[0].association.state, KIRINO_SI_ASSOCIATION_UNRESOLVED);
  CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.send(mmt_fixture::mh_sdt_message(), 0xff02);
  auto scoped = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(scoped.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_BOUND);
}

void foreign_route_needs_a_binding_and_current_mpt_on_the_advertised_packet() {
  using namespace mmt_package_fixture;
  RoutedInput input;
  input.send(advertised_packages(1, {{{0, 101}, foreign_location(2, 2)}}), 0);
  input.send(video_mpt(101), 0x8000, 2, 2, 0x61);
  input.programs();
  auto no_binding = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(no_binding.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.send({}, 0, 2, 2);
  auto no_mpt = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(no_mpt.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.send(video_mpt(101), 0x8001, 2, 2);
  auto wrong_packet = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(wrong_packet.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
  input.send(video_mpt(101), 0x8000, 2, 2);
  auto bound = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(bound.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_BOUND);
  auto wrong_port = foreign_location(2, 2);
  wrong_port[34] ^= 1;
  input.send(advertised_packages(2, {{{0, 101}, wrong_port}}), 0);
  auto unmatched = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(unmatched.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_UNRESOLVED);
}

void partial_pf_does_not_mix_unknown_and_known_route_receipts() {
  RoutedInput input;
  input.program(false, 1, 1, 0x61);
  input.send(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0);
  input.send(mmt_package_fixture::video_mpt(101), 0x8000);
  input.program(true);
  auto incomplete = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(incomplete.get())->event_count, 0u);
  input.program(false);
  auto complete = snapshot(input.analysis.get());
  CHECK_EQ(kirino_si_snapshot_view(complete.get())->event_count, 1u);
  CHECK_EQ(kirino_si_snapshot_view(complete.get())->events[0].association.state,
           KIRINO_SI_ASSOCIATION_BOUND);
}

void identified_profile_has_independent_capabilities() {
  auto analysis = create();
  feed(analysis.get(), classified_recording());
  KirinoTransportCapabilities capabilities{};
  CHECK_EQ(kirino_analysis_transport_capabilities(analysis.get(), &capabilities), KIRINO_OK);
  CHECK_EQ(capabilities.identify.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(capabilities.analyze.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(capabilities.decode.state, KIRINO_CAPABILITY_UNSUPPORTED);
  CHECK_EQ(capabilities.display.state, KIRINO_CAPABILITY_UNSUPPORTED);
  CHECK(capabilities.decode.reasons & KIRINO_CAPABILITY_REASON_FORMAT);
  CHECK(capabilities.display.reasons & KIRINO_CAPABILITY_REASON_FORMAT);
  CHECK_EQ(capabilities.save.state, KIRINO_CAPABILITY_PENDING);
  CHECK(capabilities.save.reasons & KIRINO_CAPABILITY_REASON_BOOTSTRAP);
  CHECK_EQ(kirino_analysis_transport_capabilities(nullptr, &capabilities), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_analysis_transport_capabilities(analysis.get(), nullptr), KIRINO_INVALID_DATA);
  KirinoAnalysis *ts = nullptr;
  CHECK_EQ(kirino_analysis_create(nullptr, &ts), KIRINO_OK);
  CHECK_EQ(kirino_analysis_transport_capabilities(ts, &capabilities), KIRINO_OK);
  CHECK_EQ(capabilities.identify.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(capabilities.analyze.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(capabilities.decode.state, KIRINO_CAPABILITY_PENDING);
  CHECK(capabilities.decode.reasons & KIRINO_CAPABILITY_REASON_HEADER);
  CHECK_EQ(capabilities.display.state, KIRINO_CAPABILITY_PENDING);
  CHECK_EQ(capabilities.save.state, KIRINO_CAPABILITY_PENDING);
  kirino_analysis_destroy(ts);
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
  for (const int tag : {-1, 0, 0x1230}) {
    const bool declared = tag >= 0;
    std::vector<uint8_t> descriptors;
    if (declared)
      mmt_fixture::descriptor(descriptors, 0x8011, {uint8_t(tag >> 8), uint8_t(tag)});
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
      CHECK_EQ(component.component_tag, uint16_t(tag));
  }
}

void public_raw_evidence_is_owned_and_does_not_create_a_media_origin() {
  auto analysis = create();
  auto wire = classified_recording();
  input_test::append(wire, mmt_evidence_fixture::ntp_packet(0xec));
  feed(analysis.get(), wire);
  auto result = snapshot(analysis.get());
  analysis.reset();
  wire.clear();
  wire.shrink_to_fit();
  CHECK_EQ(kirino_si_snapshot_view(result.get())->service_count, 1u);
  const auto *evidence = kirino_si_snapshot_mmt_evidence(result.get());
  CHECK(evidence);
  CHECK_EQ(evidence->flow_binding_count, 1u);
  CHECK_EQ(evidence->flow_bindings[0].context_id, 1u);
  CHECK_EQ(evidence->flow_bindings[0].flow.ip_version, 6u);
  CHECK_EQ(evidence->flow_bindings[0].generation, 1u);
  CHECK_EQ(evidence->ntp_observation_count, 1u);
  CHECK_EQ(evidence->ntp_observations[0].transmit_ntp, UINT64_C(0xec00000000000000));
  CHECK_EQ(evidence->mpt_observation_count, 1u);
  const auto &mpt = evidence->mpt_observations[0];
  CHECK_EQ(mpt.route_generation, 1u);
  CHECK_EQ(mpt.asset_count, 3u);
  CHECK_EQ(mpt.assets[0].timestamps[0].presentation_ntp, 100ULL << 32);
  CHECK_EQ(mpt.assets[0].extended_timestamps[0].pts_offsets[0], 3000u);
  CHECK(mpt.assets[0].has_declared_timescale);
  CHECK_EQ(mpt.assets[0].declared_timescale, 180000u);
  CHECK(!mpt.assets[2].has_declared_timescale);
  CHECK_EQ(evidence->routes.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(evidence->ntp.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(evidence->mpt.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(kirino_si_snapshot_view(result.get())->acquisition.clock_mapping.state,
           KIRINO_ACQUISITION_UNOBSERVED);
}

void raw_evidence_distinguishes_unobserved_ts_and_stale_publication() {
  KirinoAnalysis *ts = nullptr;
  KirinoAnalysisConfig config{};
  CHECK_EQ(kirino_analysis_create(&config, &ts), KIRINO_OK);
  auto ts_snapshot = snapshot(ts);
  CHECK(!kirino_si_snapshot_mmt_evidence(ts_snapshot.get()));
  kirino_analysis_destroy(ts);
  auto empty = create();
  auto unobserved = snapshot(empty.get());
  CHECK(kirino_si_snapshot_mmt_evidence(unobserved.get()));
  CHECK_EQ(kirino_si_snapshot_mmt_evidence(unobserved.get())->mpt.state,
           KIRINO_ACQUISITION_UNOBSERVED);
  auto wire = classified_recording();
  input_test::append(wire, mmt_evidence_fixture::ntp_packet(0));
  config.max_input_bytes = wire.size();
  auto analysis = create(config);
  feed(analysis.get(), wire);
  auto good = snapshot(analysis.get());
  const auto *before = kirino_si_snapshot_mmt_evidence(good.get());
  CHECK_EQ(before->ntp_observations[0].transmit_ntp, 0u);
  CHECK_EQ(before->mpt.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(kirino_analysis_feed(analysis.get(), wire.data(), 1, wire.size()), KIRINO_LIMIT);
  auto limited = snapshot(analysis.get());
  const auto *after = kirino_si_snapshot_mmt_evidence(limited.get());
  CHECK_EQ(after->routes.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(after->ntp.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(after->mpt.state, KIRINO_ACQUISITION_STALE);
  CHECK(after->mpt.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK_EQ(before->mpt.state, KIRINO_ACQUISITION_AVAILABLE);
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

void runner_classifies_mmt_and_replays_prefix_without_extra_physical_reads() {
  input_test::Source source(classified_recording());
  source.chunk = 31;
  auto callbacks = source.callbacks();
  KirinoAnalysisRequest request{};
  request.information =
      KIRINO_INFO_INPUT | KIRINO_INFO_SERVICES | KIRINO_INFO_EVENTS | KIRINO_INFO_BROADCAST_TIME;
  request.max_input_bytes = source.bytes.size();
  request.max_reads = 1024;
  KirinoAnalysisRun *created = nullptr;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &created), KIRINO_OK);
  std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
      created, kirino_analysis_run_destroy);
  KirinoAnalysisRunState state{};
  for (size_t i = 0; i < 1024; ++i) {
    CHECK_EQ(kirino_analysis_run_query(run.get(), &state), KIRINO_OK);
    if (state.end != KIRINO_RUN_ACTIVE)
      break;
    CHECK_EQ(kirino_analysis_run_step(run.get()), KIRINO_OK);
  }
  CHECK_EQ(state.format.inner, KIRINO_INNER_MMT);
  CHECK_EQ(state.end, KIRINO_RUN_SATISFIED);
  CHECK_EQ(state.source_bytes, source.cursor);
  CHECK_EQ(state.source_reads, source.reads.load());
  CHECK(!state.media_backend_started);
  KirinoAnalysisResult *result = nullptr;
  CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
  run.reset();
  source.bytes.clear();
  source.bytes.shrink_to_fit();
  const auto &v = *kirino_analysis_result_view(result);
  CHECK(v.si);
  CHECK(!v.media);
  CHECK_EQ(v.state.format.observed_profiles,
           uint32_t(KIRINO_IDENTIFY_TLV | KIRINO_IDENTIFY_MMTP_V0_HCFB));
  CHECK_EQ(v.transport_capabilities.identify.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(v.transport_capabilities.analyze.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(v.transport_capabilities.decode.state, KIRINO_CAPABILITY_UNSUPPORTED);
  CHECK_EQ(v.transport_capabilities.display.state, KIRINO_CAPABILITY_UNSUPPORTED);
  CHECK_EQ(v.transport_capabilities.save.state, KIRINO_CAPABILITY_PENDING);
  CHECK(v.transport_capabilities.save.reasons & KIRINO_CAPABILITY_REASON_BOOTSTRAP);
  const auto &si = *kirino_si_snapshot_view(v.si);
  CHECK_EQ(si.event_count, 1u);
  CHECK_EQ(si.service_count, 1u);
  CHECK_EQ(si.services[0].transport.kind, KIRINO_TRANSPORT_MMT);
  kirino_analysis_result_release(result);
}

void runner_parent_admission_preserves_terminal_result_before_backend_creation() {
  input_test::Source source(classified_recording());
  auto callbacks = source.callbacks();
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_EVENTS;
  request.max_retained_bytes = 65536;
  KirinoAnalysisRun *created = nullptr;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &created), KIRINO_OK);
  std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
      created, kirino_analysis_run_destroy);
  KirinoAnalysisResult *early = nullptr;
  CHECK_EQ(kirino_analysis_run_result(run.get(), &early), KIRINO_OK);
  CHECK(!kirino_analysis_result_view(early)->si);
  KirinoAnalysisRunState state{};
  CHECK_EQ(kirino_analysis_run_query(run.get(), &state), KIRINO_OK);
  const auto envelope = sizeof(KirinoInformationBytes) + 64;
  CHECK(state.retained_bytes + envelope < request.max_retained_bytes);
  KirinoInformationBytes *held = nullptr;
  CHECK_EQ(kirino_analysis_result_reserve_copied_bytes(
               early, request.max_retained_bytes - state.retained_bytes - envelope, &held),
           KIRINO_OK);
  CHECK_EQ(kirino_analysis_run_step(run.get()), KIRINO_OK);
  CHECK_EQ(kirino_analysis_run_query(run.get(), &state), KIRINO_OK);
  CHECK_EQ(state.end, KIRINO_RUN_RETAIN_LIMIT);
  CHECK_EQ(state.format.inner, KIRINO_INNER_MMT);
  CHECK_LE(state.retained_bytes, request.max_retained_bytes);
  KirinoAnalysisResult *terminal = nullptr;
  CHECK_EQ(kirino_analysis_run_result(run.get(), &terminal), KIRINO_OK);
  CHECK(terminal);
  CHECK_EQ(kirino_analysis_result_view(terminal)->state.end, KIRINO_RUN_RETAIN_LIMIT);
  run.reset();
  kirino_analysis_result_release(early);
  kirino_analysis_result_release(terminal);
  kirino_information_bytes_release(held);
}

void unsupported_or_cancelled_data_requests_still_return_owned_result() {
  for (const bool cancel : {false, true}) {
    input_test::Source source(classified_recording());
    auto callbacks = source.callbacks();
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_DATA_EVENTS;
    KirinoAnalysisRun *created = nullptr;
    CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &created), KIRINO_OK);
    std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
        created, kirino_analysis_run_destroy);
    if (cancel)
      kirino_analysis_run_cancel(run.get());
    CHECK_EQ(kirino_analysis_run_step(run.get()), KIRINO_OK);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
    run.reset();
    const auto &view = *kirino_analysis_result_view(result);
    CHECK_EQ(view.state.end, cancel ? KIRINO_RUN_CANCELLED : KIRINO_RUN_UNSUPPORTED);
    CHECK(!view.data_events && !view.broadcast_baseline && !view.si);
    kirino_analysis_result_release(result);
  }
}

void runner_waits_for_late_context_within_the_same_physical_read_budget() {
  auto bytes = recording();
  const auto padding = mmt_fixture::tlv(0xff, std::vector<uint8_t>(60000, 0xff));
  for (size_t i = 0; i < 10; ++i)
    input_test::append(bytes, padding);
  const auto incomplete = bytes;
  input_test::append(bytes, classified_recording());

  struct Case {
    uint32_t information, unsupported;
    uint64_t max_bytes, max_reads;
    KirinoAnalysisRunEnd end;
    KirinoInputInner inner;
    bool has_context;
  };

  const Case cases[]{
      {KIRINO_INFO_EVENTS, 0, 0, 1024, KIRINO_RUN_SATISFIED, KIRINO_INNER_MMT, true},
      {KIRINO_INFO_EVENTS, 0, 65536, 1024, KIRINO_RUN_BYTE_LIMIT, KIRINO_INNER_UNKNOWN, true},
      {KIRINO_INFO_INPUT, 0, 0, 1024, KIRINO_RUN_SATISFIED, KIRINO_INNER_UNKNOWN, true},
      {KIRINO_INFO_EVENTS, 0, 0, 1024, KIRINO_RUN_EOF, KIRINO_INNER_UNKNOWN, false},
      {KIRINO_INFO_EVENTS, 0, 0, 2, KIRINO_RUN_READ_LIMIT, KIRINO_INNER_UNKNOWN, true},
      {KIRINO_INFO_RAW_SI, KIRINO_INFO_RAW_SI, 0, 1024, KIRINO_RUN_UNSUPPORTED,
       KIRINO_INNER_UNKNOWN, true}};
  for (const auto &c : cases) {
    input_test::Source source(c.has_context ? bytes : incomplete);
    source.chunk = 4096;
    auto callbacks = source.callbacks();
    KirinoAnalysisRequest request{};
    request.information = c.information;
    request.max_input_bytes = c.max_bytes ? c.max_bytes : source.bytes.size() + 1;
    request.max_reads = c.max_reads;
    KirinoAnalysisRun *created = nullptr;
    CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &created), KIRINO_OK);
    std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
        created, kirino_analysis_run_destroy);
    KirinoAnalysisRunState state{};
    for (size_t i = 0; i < 1024; ++i) {
      CHECK_EQ(kirino_analysis_run_query(run.get(), &state), KIRINO_OK);
      if (state.end != KIRINO_RUN_ACTIVE)
        break;
      CHECK_EQ(kirino_analysis_run_step(run.get()), KIRINO_OK);
    }
    CHECK_EQ(state.end, c.end);
    CHECK_EQ(state.unsupported, c.unsupported);
    if (c.end == KIRINO_RUN_READ_LIMIT) {
      CHECK_EQ(state.format.end_reason, KIRINO_INPUT_END_READ_LIMIT);
      CHECK_EQ(state.format.read_count, state.source_reads);
    }
    CHECK_EQ(state.format.outer, KIRINO_OUTER_TLV);
    CHECK_EQ(state.format.inner, c.inner);
    CHECK_EQ(state.source_bytes, source.cursor);
    CHECK_EQ(state.source_reads, source.reads.load());
    CHECK_LE(state.source_bytes, request.max_input_bytes);
    if (c.information == KIRINO_INFO_INPUT || c.information == KIRINO_INFO_RAW_SI)
      CHECK(state.source_bytes < 600000);
    CHECK(!state.media_backend_started);
  }
}

void late_context_probe_preserves_cancellation_and_deadline_evidence() {
  for (const bool deadline : {false, true}) {
    auto bytes = recording();
    input_test::append(bytes, mmt_fixture::tlv(0xff, std::vector<uint8_t>(60000, 0xff)));

    struct Window {
      input_test::Source source;
    } window{input_test::Source(std::move(bytes))};

    window.source.chunk = 4096;
    KirinoSource callbacks{&window,
                           [](void *p) {
                             auto &s = static_cast<Window *>(p)->source;
                             return s.callbacks().info(&s);
                           },
                           [](void *p, uint8_t *data, size_t size) {
                             auto &s = static_cast<Window *>(p)->source;
                             if (s.cursor >= 4096)
                               s.blocked = true;
                             return s.callbacks().read(&s, data, size);
                           },
                           nullptr,
                           [](void *p) {
                             auto &s = static_cast<Window *>(p)->source;
                             s.callbacks().cancel(&s);
                           },
                           [](void *p) {
                             auto &s = static_cast<Window *>(p)->source;
                             s.callbacks().retain(&s);
                           },
                           [](void *p) {
                             auto &s = static_cast<Window *>(p)->source;
                             s.callbacks().release(&s);
                           }};
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_EVENTS;
    request.max_milliseconds = deadline ? 250 : 30000;
    KirinoAnalysisRun *created = nullptr;
    CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &created), KIRINO_OK);
    std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
        created, kirino_analysis_run_destroy);
    auto operation =
        std::async(std::launch::async, [&] { return kirino_analysis_run_step(run.get()); });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (window.source.reads.load() < 2 && std::chrono::steady_clock::now() < until &&
           operation.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
      std::this_thread::yield();
    if (!deadline)
      kirino_analysis_run_cancel(run.get());
    const auto ready = operation.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if (!ready)
      kirino_analysis_run_cancel(run.get());
    CHECK_EQ(operation.get(), KIRINO_OK);
    CHECK(ready);
    CHECK_EQ(window.source.reads.load(), 2u);
    KirinoAnalysisRunState state{};
    CHECK_EQ(kirino_analysis_run_query(run.get(), &state), KIRINO_OK);
    CHECK_EQ(state.end, deadline ? KIRINO_RUN_DEADLINE : KIRINO_RUN_CANCELLED);
    CHECK_EQ(state.format.outer, KIRINO_OUTER_TLV);
    CHECK_EQ(state.format.inner, KIRINO_INNER_UNKNOWN);
    CHECK_EQ(state.format.state, KIRINO_INPUT_IDENTIFIED);
    CHECK_EQ(state.format.read_count, state.source_reads);
    CHECK_EQ(state.source_bytes, 4096u);
    CHECK_EQ(state.unsupported, 0u);
    CHECK_EQ(state.format.end_reason,
             deadline ? KIRINO_INPUT_END_DEADLINE : KIRINO_INPUT_END_CANCELLED);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
    CHECK(!kirino_analysis_result_view(result)->si);
    kirino_analysis_result_release(result);
  }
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

int main(int argc, char **argv) {
  if (argc == 3 && std::string_view(argv[1]) == "--write-fixture") {
    const auto bytes = classified_recording();
    std::ofstream out(argv[2], std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    return out ? 0 : 1;
  }
  if (argc != 1)
    return 2;
  actual_scope_roster_and_current_mpt_bind_the_same_canonical_service();
  late_header_and_rebind_require_fresh_roster_mpt_and_each_si_receipt();
  foreign_location_matches_advertised_fields_without_creating_a_source_context_service();
  full_packages_with_the_same_lower_service_bits_are_ambiguous();
  other_tables_and_unrelated_actual_contexts_cannot_prove_a_roster_scope();
  foreign_route_needs_a_binding_and_current_mpt_on_the_advertised_packet();
  partial_pf_does_not_mix_unknown_and_known_route_receipts();
  identified_profile_has_independent_capabilities();
  public_raw_evidence_is_owned_and_does_not_create_a_media_origin();
  raw_evidence_distinguishes_unobserved_ts_and_stale_publication();
  typed_publication_survives_input_and_analysis();
  snapshots_share_views_and_copy_quota_outlives_producer();
  epochs_retire_authority_without_invalidating_old_snapshot();
  finite_input_and_snapshot_limits_are_explicit();
  component_tag_requires_evidence_and_keeps_all_sixteen_bits();
  inventory_without_mpt_does_not_become_stale_components();
  continuous_pressure_drops_input_and_reacquires_without_blocking_reads();
  eof_during_continuous_reacquisition_preserves_stale_publication();
  runner_classifies_mmt_and_replays_prefix_without_extra_physical_reads();
  runner_parent_admission_preserves_terminal_result_before_backend_creation();
  unsupported_or_cancelled_data_requests_still_return_owned_result();
  runner_waits_for_late_context_within_the_same_physical_read_budget();
  late_context_probe_preserves_cancellation_and_deadline_evidence();
  incompatible_requests_do_not_dereference_ts_state();
}
