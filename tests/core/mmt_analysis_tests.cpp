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
#include <utility>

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
  std::optional<bool> ordinary_v6;
  uint64_t offset = 0;
  uint32_t sequence = 1;

  explicit RoutedInput(std::optional<bool> ordinary = {}) : ordinary_v6(ordinary) {}

  void send(std::vector<uint8_t> message, uint16_t packet, uint16_t context = 1,
            uint8_t address = 1, uint8_t mode = 0x60) {
    if (!message.empty() && message[0] == 0x80)
      mmt_information_fixture::seal(message);
    const auto payload = mmt_fixture::signalling_mmtp(sequence++, 0, message, packet);
    auto bytes = mmt_evidence_fixture::compressed(context, mode, payload, address);
    if (ordinary_v6)
      bytes = mmt_evidence_fixture::ordinary(*ordinary_v6, payload, uint16_t(0x1234 + context),
                                             address);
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

void ordinary_udp_exposes_actual_context_in_owned_typed_views() {
  for (const bool v6 : {false, true}) {
    RoutedInput input(v6);
    input.send(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0);
    input.send(mmt_package_fixture::video_mpt(101), 0x8000);
    input.programs();
    input.send(mmt_fixture::mh_sdt_message(), 0xff02);
    auto result = snapshot(input.analysis.get());
    input.analysis.reset();
    const auto &view = *kirino_si_snapshot_view(result.get());
    CHECK_EQ(view.service_count, 1u);
    CHECK_EQ(view.event_count, 1u);
    CHECK_EQ(view.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
    CHECK_EQ(view.events[0].association.service.value, view.services[0].id.value);
    const KirinoMMTContextView contexts[] = {
        view.services[0].transport.value.mmt.context,
        view.services[0].components[0].transport.value.mmt.context,
        view.events[0].source.value.mmt.context,
        view.events[0].subject.value.mmt.context,
        view.service_details[0].source.value.mmt.context,
        view.programs[0].source.value.mmt.context};
    for (const auto &context : contexts) {
      CHECK_EQ(context.kind, KIRINO_MMT_CONTEXT_ORDINARY_UDP);
      CHECK_EQ(context.value.ordinary_udp.ip_version, v6 ? 6u : 4u);
      CHECK_EQ(context.value.ordinary_udp.source[0], 1u);
      CHECK_EQ(context.value.ordinary_udp.source_port, 0x1235u);
      CHECK_EQ(context.value.ordinary_udp.destination_port, 0x5678u);
    }
    const auto &evidence = *kirino_si_snapshot_mmt_evidence(result.get());
    CHECK_EQ(evidence.flow_binding_count, 1u);
    CHECK_EQ(evidence.mpt_observation_count, 1u);
    CHECK_EQ(evidence.flow_bindings[0].context.kind, KIRINO_MMT_CONTEXT_ORDINARY_UDP);
    CHECK_EQ(evidence.mpt_observations[0].transport.value.mmt.context.kind,
             KIRINO_MMT_CONTEXT_ORDINARY_UDP);
  }
}

void ordinary_udp_runner_reports_analysis_without_media_or_restart_claims() {
  for (const bool v6 : {false, true}) {
    std::vector<uint8_t> bytes;
    for (uint32_t sequence = 1; sequence <= 3; ++sequence) {
      const auto payload =
          mmt_fixture::signalling_mmtp(sequence, 0, mmt_fixture::discovery_message());
      auto ip = v6 ? input_test::ipv6(payload) : input_test::ipv4(payload);
      input_test::seal_udp_checksums(ip);
      input_test::append(bytes, input_test::tlv(v6 ? 2 : 1, ip));
    }
    input_test::pad_tlv(bytes);
    input_test::Source source(bytes);
    auto callbacks = source.callbacks();
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_INVENTORY | KIRINO_INFO_COMPONENTS;
    KirinoAnalysisRun *raw = nullptr;
    CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &raw), KIRINO_OK);
    std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
        raw, kirino_analysis_run_destroy);
    KirinoAnalysisRunState state{};
    for (size_t step = 0; step < 128; ++step) {
      CHECK_EQ(kirino_analysis_run_query(raw, &state), KIRINO_OK);
      if (state.end != KIRINO_RUN_ACTIVE)
        break;
      CHECK_EQ(kirino_analysis_run_step(raw), KIRINO_OK);
    }
    CHECK_EQ(state.end, KIRINO_RUN_SATISFIED);
    CHECK(state.format.observed_profiles & KIRINO_IDENTIFY_MMTP_V0_UDP);
    CHECK(!state.media_backend_started);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(raw, &result), KIRINO_OK);
    std::unique_ptr<KirinoAnalysisResult, decltype(&kirino_analysis_result_release)> owner(
        result, kirino_analysis_result_release);
    const auto &view = *kirino_analysis_result_view(result);
    CHECK_EQ(view.transport_capabilities.analyze.state, KIRINO_CAPABILITY_AVAILABLE);
    CHECK_EQ(view.transport_capabilities.decode.state, KIRINO_CAPABILITY_PENDING);
    CHECK_EQ(view.transport_capabilities.display.state, KIRINO_CAPABILITY_PENDING);
    CHECK_EQ(view.transport_capabilities.save.state, KIRINO_CAPABILITY_PENDING);
    CHECK(view.transport_capabilities.save.reasons & KIRINO_CAPABILITY_REASON_BOOTSTRAP);
    CHECK_EQ(kirino_si_snapshot_view(view.si)->services[0].transport.value.mmt.context.kind,
             KIRINO_MMT_CONTEXT_ORDINARY_UDP);
  }
}

void mixed_carriers_keep_equal_tuple_candidates_ambiguous_and_retire_omitted_packages() {
  using namespace mmt_package_fixture;
  for (const bool v6 : {false, true}) {
    RoutedInput input;
    input.send(advertised_packages(1, {{{0, 101}, foreign_location(v6 ? 2 : 1, 2)}}), 0);
    input.ordinary_v6 = v6;
    input.send(video_mpt(101), 0x8000, 0, 2);
    input.ordinary_v6.reset();
    input.programs();
    auto bound = snapshot(input.analysis.get());
    const auto &first = *kirino_si_snapshot_view(bound.get());
    CHECK_EQ(first.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
    CHECK_EQ(first.services[0].transport.value.mmt.context.kind, KIRINO_MMT_CONTEXT_ORDINARY_UDP);
    input.send({}, 0, 3, 2, v6 ? 0x60 : 0x20);
    auto ambiguous = snapshot(input.analysis.get());
    CHECK_EQ(kirino_si_snapshot_view(ambiguous.get())->events[0].association.state,
             KIRINO_SI_ASSOCIATION_AMBIGUOUS);
    const auto &routes = *kirino_si_snapshot_mmt_evidence(ambiguous.get());
    CHECK_EQ(routes.flow_binding_count, 3u);
    CHECK_EQ(routes.flow_bindings[1].context.kind, KIRINO_MMT_CONTEXT_ORDINARY_UDP);
    CHECK_EQ(routes.flow_bindings[2].context.kind, KIRINO_MMT_CONTEXT_HCFB);
    CHECK_EQ(routes.flow_bindings[1].flow.source_port, routes.flow_bindings[2].flow.source_port);
    CHECK(std::equal(std::begin(routes.flow_bindings[1].flow.source),
                     std::end(routes.flow_bindings[1].flow.source),
                     std::begin(routes.flow_bindings[2].flow.source)));
    input.send(package_list(2, {}), 0);
    auto retired = snapshot(input.analysis.get());
    CHECK_EQ(kirino_si_snapshot_view(retired.get())->service_count, 0u);
    CHECK_EQ(first.events[0].association.state, KIRINO_SI_ASSOCIATION_BOUND);
  }
}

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
    CHECK_EQ(view.services[0].transport.value.mmt.context.value.hcfb_cid, 2u);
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
  CHECK_EQ(capabilities.decode.state, KIRINO_CAPABILITY_PENDING);
  CHECK_EQ(capabilities.display.state, KIRINO_CAPABILITY_PENDING);
  CHECK(capabilities.decode.reasons & KIRINO_CAPABILITY_REASON_HEADER);
  CHECK(capabilities.display.reasons & KIRINO_CAPABILITY_REASON_HEADER);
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
  CHECK_EQ(evidence->flow_bindings[0].context.value.hcfb_cid, 1u);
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
  CHECK_EQ(v.transport_capabilities.decode.state, KIRINO_CAPABILITY_PENDING);
  CHECK_EQ(v.transport_capabilities.display.state, KIRINO_CAPABILITY_PENDING);
  CHECK_EQ(v.transport_capabilities.save.state, KIRINO_CAPABILITY_PENDING);
  CHECK(v.transport_capabilities.save.reasons & KIRINO_CAPABILITY_REASON_BOOTSTRAP);
  const auto &si = *kirino_si_snapshot_view(v.si);
  CHECK_EQ(si.event_count, 1u);
  CHECK_EQ(si.service_count, 1u);
  CHECK_EQ(si.services[0].transport.kind, KIRINO_TRANSPORT_MMT);
  kirino_analysis_result_release(result);
}

void runner_reuses_the_owned_source_without_pinning_prior_observers() {
  KirinoSourceIdentity *created_identity = nullptr;
  CHECK_EQ(kirino_source_identity_create(&created_identity), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      created_identity, kirino_source_identity_release);
  const auto expected_source = kirino_source_identity_id(identity.get());
  using Result = std::unique_ptr<KirinoAnalysisResult, decltype(&kirino_analysis_result_release)>;
  std::vector<Result> retained;
  uint64_t selected = 0;
  for (size_t observation = 0; observation < 20; ++observation) {
    input_test::Source source(classified_recording());
    auto callbacks = source.callbacks();
    KirinoAnalysisRequest request{};
    request.identity = identity.get();
    request.information = KIRINO_INFO_INVENTORY | KIRINO_INFO_COMPONENTS;
    KirinoAnalysisRun *created = nullptr;
    CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &created), KIRINO_OK);
    std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
        created, kirino_analysis_run_destroy);
    KirinoAnalysisRunState state{};
    for (size_t step = 0; step < 1024; ++step) {
      CHECK_EQ(kirino_analysis_run_query(run.get(), &state), KIRINO_OK);
      if (state.end != KIRINO_RUN_ACTIVE)
        break;
      CHECK_EQ(kirino_analysis_run_step(run.get()), KIRINO_OK);
    }
    CHECK_EQ(state.end, KIRINO_RUN_SATISFIED);
    CHECK_EQ(state.format.source.value, expected_source.value);
    CHECK(state.acquisition.observation.acquisition_epoch > observation);
    CHECK(!state.media_backend_started);
    KirinoAnalysisResult *result = nullptr;
    CHECK_EQ(kirino_analysis_run_result(run.get(), &result), KIRINO_OK);
    retained.emplace_back(result, kirino_analysis_result_release);
    run.reset();
    CHECK_EQ(source.references.load(), 0u);
    const auto &view = *kirino_si_snapshot_view(kirino_analysis_result_view(result)->si);
    CHECK_EQ(view.service_count, 1u);
    CHECK_EQ(view.services[0].id.source.value, expected_source.value);
    CHECK(view.services[0].id.value > UINT32_MAX);
    if (!selected)
      selected = view.services[0].id.value;
    CHECK_EQ(view.services[0].id.value, selected);
  }
  CHECK_EQ(kirino_si_snapshot_view(kirino_analysis_result_view(retained.front().get())->si)
               ->services[0]
               .id.value,
           selected);
}

void invalid_tagged_selection_is_rejected_before_acquisition() {
  const KirinoServiceSelector invalid[] = {{KIRINO_SERVICE_TS, {.ts_service_id = 0}},
                                           {KIRINO_SERVICE_CANONICAL, {.canonical = {{0}, 1}}},
                                           {KIRINO_SERVICE_CANONICAL, {.canonical = {{1}, 0}}},
                                           {99, {}}};
  for (const auto selection : invalid) {
    KirinoAnalysisConfig config{};
    config.transport = KIRINO_TRANSPORT_MMT;
    config.selection = selection;
    KirinoAnalysis *raw = nullptr;
    const auto status = kirino_analysis_create(&config, &raw);
    Analysis cleanup(raw, kirino_analysis_destroy);
    CHECK_EQ(status, KIRINO_INVALID_DATA);
    CHECK(!raw);
    input_test::Source source(classified_recording());
    auto callbacks = source.callbacks();
    KirinoAnalysisRequest request{};
    request.information = KIRINO_INFO_INPUT;
    request.selection = selection;
    KirinoAnalysisRun *created = nullptr;
    const auto runner_status = kirino_analysis_run_create(&callbacks, &request, &created);
    std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
        created, kirino_analysis_run_destroy);
    CHECK_EQ(runner_status, KIRINO_INVALID_DATA);
    CHECK(!created);
    CHECK_EQ(source.reads.load(), 0u);
  }
}

void canonical_analysis_waits_for_its_own_mpt_and_projects_only_the_selected_service() {
  RoutedInput producer;
  producer.send(mmt_package_fixture::video_mpt(101), 0x8000);
  producer.send(mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  auto historical = snapshot(producer.analysis.get());
  const auto selected = kirino_si_snapshot_view(historical.get())->services[1].id;
  auto *shared = kirino_analysis_identity(producer.analysis.get());
  kirino_source_identity_retain(shared);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      shared, kirino_source_identity_release);
  producer.analysis.reset();
  KirinoAnalysisConfig config{};
  config.identity = identity.get();
  config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = selected}};
  KirinoAnalysis *created = nullptr;
  CHECK_EQ(kirino_analysis_create(&config, &created), KIRINO_OK);
  Analysis analysis(created, kirino_analysis_destroy);
  auto first = mmt_package_fixture::wire(
      1, mmt_package_fixture::package_list(1, {{101, 0x8000}, {102, 0x8001}, {103, 0x8002}}));
  input_test::append(first,
                     mmt_package_fixture::wire(2, mmt_package_fixture::video_mpt(101), 0x8000));
  feed(analysis.get(), first);
  auto pending = snapshot(analysis.get());
  CHECK(kirino_si_snapshot_mmt_evidence(pending.get()));
  KirinoAcquisitionSummary state{};
  CHECK_EQ(kirino_analysis_query(analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.selection.acquisition.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK_EQ(state.selection.selected_service.value, 0u);
  CHECK_EQ(kirino_si_snapshot_view(pending.get())->service_count, 0u);
  const auto second =
      mmt_package_fixture::wire(3, mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  feed(analysis.get(), second, first.size());
  auto acquired = snapshot(analysis.get());
  CHECK_EQ(kirino_analysis_query(analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(state.components.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(state.selection.selected_service.source.value, selected.source.value);
  CHECK_EQ(state.selection.selected_service.value, selected.value);
  CHECK_EQ(state.selection.observation.source.value, selected.source.value);
  CHECK_EQ(state.selection.observation.acquisition_epoch, state.observation.acquisition_epoch);
  const auto &view = *kirino_si_snapshot_view(acquired.get());
  CHECK_EQ(view.service_count, 1u);
  CHECK_EQ(view.services[0].component_count, 1u);
  CHECK_EQ(view.services[0].id.value, selected.value);
  CHECK_EQ(view.services[0].components[0].id.source.value, selected.source.value);
  CHECK(view.services[0].components[0].id.value > UINT32_MAX);
  CHECK_EQ(kirino_si_snapshot_view(historical.get())->service_count, 2u);
}

void input_only_requests_validate_selection_before_satisfaction() {
  input_test::Source source(classified_recording());
  auto callbacks = source.callbacks();
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_INPUT;
  request.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 101}};
  KirinoAnalysisRun *raw = nullptr;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &raw), KIRINO_OK);
  std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
      raw, kirino_analysis_run_destroy);
  CHECK_EQ(kirino_analysis_run_step(raw), KIRINO_OK);
  KirinoAnalysisRunState state{};
  CHECK_EQ(kirino_analysis_run_query(raw, &state), KIRINO_OK);
  CHECK_EQ(state.end, KIRINO_RUN_UNSUPPORTED);
  CHECK_EQ(state.acquisition.selection.acquisition.state, KIRINO_ACQUISITION_UNSUPPORTED);
  run.reset();
  KirinoSourceIdentity *created = nullptr;
  CHECK_EQ(kirino_source_identity_create(&created), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      created, kirino_source_identity_release);
  request.identity = created;
  request.selection = {KIRINO_SERVICE_CANONICAL,
                       {.canonical = {kirino_source_identity_id(created), UINT64_C(1) << 40}}};
  input_test::Source unknown(classified_recording());
  callbacks = unknown.callbacks();
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &raw), KIRINO_OK);
  run.reset(raw);
  CHECK_EQ(kirino_analysis_run_step(raw), KIRINO_OK);
  CHECK_EQ(kirino_analysis_run_query(raw, &state), KIRINO_OK);
  CHECK_EQ(state.end, KIRINO_RUN_STALE);
  CHECK_EQ(state.acquisition.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
  run.reset();
  raw = nullptr;
  ++request.selection.value.canonical.source.value;
  input_test::Source different(classified_recording());
  callbacks = different.callbacks();
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &raw), KIRINO_SOURCE_CHANGED);
  CHECK(!raw);
  CHECK_EQ(different.reads.load(), 0u);
}

void canonical_consumer_latches_an_omission_before_its_first_mpt() {
  RoutedInput producer;
  producer.send(mmt_package_fixture::package_list(1, {{101, 0x8000}, {102, 0x8001}}), 0);
  producer.send(mmt_package_fixture::video_mpt(101), 0x8000);
  producer.send(mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  auto historical = snapshot(producer.analysis.get());
  const auto target = kirino_si_snapshot_view(historical.get())->services[1].id;
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.identity = kirino_analysis_identity(producer.analysis.get());
  config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = target}};
  RoutedInput consumer;
  consumer.analysis = create(config);
  consumer.send(mmt_package_fixture::package_list(2, {{101, 0x8000}}), 0);
  KirinoAcquisitionSummary state{};
  CHECK_EQ(kirino_analysis_query(consumer.analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
  consumer.send(mmt_package_fixture::package_list(3, {{101, 0x8000}, {102, 0x8001}}), 0);
  consumer.send(mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  CHECK_EQ(kirino_analysis_query(consumer.analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(kirino_si_snapshot_view(snapshot(consumer.analysis.get()).get())->service_count, 0u);
  CHECK_EQ(kirino_si_snapshot_view(snapshot(producer.analysis.get()).get())->services[1].id.value,
           target.value);
  CHECK_EQ(kirino_analysis_begin_epoch(consumer.analysis.get(), consumer.offset, nullptr),
           KIRINO_OK);
  consumer.send(mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  CHECK_EQ(kirino_analysis_query(consumer.analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.selection.acquisition.state, KIRINO_ACQUISITION_STALE);
}

void parser_pressure_does_not_become_a_stale_service_refusal() {
  auto bytes = mmt_evidence_fixture::compressed(
      1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::video_mpt(101), 0x8000), 1);
  for (uint16_t i = 1; i < 65; ++i)
    input_test::append(
        bytes, mmt_evidence_fixture::compressed(
                   1, 0x61,
                   mmt_fixture::signalling_mmtp(
                       i + 1, 0, mmt_package_fixture::video_mpt(101 + i, 0xf300 + i), 0x8000 + i)));
  input_test::append(bytes, mmt_fixture::tlv(0xff, {0xff, 0xff}));
  input_test::Source source(std::move(bytes));
  auto callbacks = source.callbacks();
  KirinoAnalysisRequest request{};
  request.information = KIRINO_INFO_SERVICES;
  KirinoAnalysisRun *raw = nullptr;
  CHECK_EQ(kirino_analysis_run_create(&callbacks, &request, &raw), KIRINO_OK);
  std::unique_ptr<KirinoAnalysisRun, decltype(&kirino_analysis_run_destroy)> run(
      raw, kirino_analysis_run_destroy);
  KirinoAnalysisRunState state{};
  do {
    CHECK_EQ(kirino_analysis_run_step(raw), KIRINO_OK);
    CHECK_EQ(kirino_analysis_run_query(raw, &state), KIRINO_OK);
  } while (state.end == KIRINO_RUN_ACTIVE);
  CHECK_EQ(state.end, KIRINO_RUN_RETAIN_LIMIT);
  CHECK_EQ(state.status, KIRINO_LIMIT);
  CHECK(state.acquisition.selection.acquisition.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
}

void canonical_information_does_not_satisfy_from_unrelated_si() {
  RoutedInput producer;
  producer.send(mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  auto historical = snapshot(producer.analysis.get());
  const auto selected = kirino_si_snapshot_view(historical.get())->services[0].id;
  KirinoAnalysisConfig config{};
  config.identity = kirino_analysis_identity(producer.analysis.get());
  config.selection = {KIRINO_SERVICE_CANONICAL, {.canonical = selected}};
  RoutedInput consumer;
  consumer.analysis = create(config);
  consumer.send(mmt_package_fixture::package_list(1, {{101, 0x8000}, {102, 0x8001}}), 0);
  consumer.send(mmt_package_fixture::video_mpt(101), 0x8000);
  consumer.send(mmt_package_fixture::video_mpt(102, 0xf301), 0x8001);
  consumer.programs();
  consumer.send(mmt_fixture::mh_sdt_message(), 0xff02);
  KirinoAcquisitionSummary state{};
  CHECK_EQ(kirino_analysis_query(consumer.analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.selection.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(state.services.state, KIRINO_ACQUISITION_UNOBSERVED);
  CHECK_EQ(state.events.state, KIRINO_ACQUISITION_UNOBSERVED);
  auto unrelated = snapshot(consumer.analysis.get());
  const auto &before = *kirino_si_snapshot_view(unrelated.get());
  CHECK_EQ(before.service_details_count, 0u);
  CHECK_EQ(before.event_count, 0u);
  CHECK_EQ(before.program_count, 0u);
  for (bool following : {false, true}) {
    auto message = mmt_fixture::mh_eit_message();
    message[9] = 102;
    message[12] = message[17] = 1;
    if (following) {
      message[11] = 1;
      message.resize(5 + 14 + 4);
    }
    consumer.send(std::move(message), 0xff02);
  }
  auto service = mmt_fixture::mh_sdt_message();
  service[17] = 102;
  service[10] = 0xc9;
  consumer.send(std::move(service), 0xff02);
  CHECK_EQ(kirino_analysis_query(consumer.analysis.get(), &state), KIRINO_OK);
  CHECK_EQ(state.services.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(state.events.state, KIRINO_ACQUISITION_AVAILABLE);
  auto own = snapshot(consumer.analysis.get());
  const auto &after = *kirino_si_snapshot_view(own.get());
  CHECK_EQ(after.service_details_count, 1u);
  CHECK_EQ(after.event_count, 1u);
  CHECK_EQ(after.program_count, 2u);
  CHECK_EQ(after.events[0].association.service.value, selected.value);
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
    request.max_milliseconds = 30000;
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
    if (state.end != c.end)
      throw std::runtime_error("late context end expected " + std::to_string(c.end) +
                               ", observed " + std::to_string(state.end) +
                               ", elapsed milliseconds " +
                               std::to_string(state.elapsed_milliseconds) + ", source bytes " +
                               std::to_string(state.source_bytes));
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

void information_only_clock_query_retains_its_actual_observation_without_a_media_origin() {
  auto analysis = create();
  feed(analysis.get(), classified_recording());
  CHECK_EQ(kirino_analysis_finish(analysis.get()), KIRINO_OK);
  KirinoAcquisitionSummary summary{};
  CHECK_EQ(kirino_analysis_query(analysis.get(), &summary), KIRINO_OK);
  KirinoClockSnapshot *created = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(analysis.get(), &created), KIRINO_OK);
  CHECK(created);
  std::unique_ptr<KirinoClockSnapshot, decltype(&kirino_clock_snapshot_release)> clock(
      created, kirino_clock_snapshot_release);
  const auto *view = kirino_clock_snapshot_view(clock.get());
  CHECK(view);
  CHECK_EQ(view->observation.source.value, summary.observation.source.value);
  CHECK_EQ(view->observation.acquisition_epoch, summary.observation.acquisition_epoch);
  CHECK_EQ(view->acquisition.state, summary.clock_mapping.state);
  CHECK_EQ(view->acquisition.reasons, summary.clock_mapping.reasons);
  CHECK(!view->origin_observed);
  CHECK(!view->recording_origin.media_origin.valid);
  analysis.reset();
  CHECK_EQ(kirino_clock_snapshot_view(clock.get())->observation.source.value,
           summary.observation.source.value);
}

void clock_queries_share_the_actual_snapshot_quota_and_recover_after_release() {
  KirinoAnalysisConfig config{};
  config.max_snapshots = 1;
  auto analysis = create(config);
  feed(analysis.get(), classified_recording());
  KirinoAnalysisProgress before{}, held{}, released{};
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &before), KIRINO_OK);
  KirinoClockSnapshot *first = nullptr, *second = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(analysis.get(), &first), KIRINO_OK);
  CHECK(first);
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &held), KIRINO_OK);
  CHECK_EQ(held.outstanding_snapshots, before.outstanding_snapshots + 1);
  CHECK(held.snapshot_bytes > before.snapshot_bytes);
  CHECK_EQ(kirino_analysis_clock_snapshot(analysis.get(), &second), KIRINO_LIMIT);
  CHECK(!second);
  CHECK(kirino_clock_snapshot_view(first));
  kirino_clock_snapshot_release(first);
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &released), KIRINO_OK);
  CHECK_EQ(released.outstanding_snapshots, before.outstanding_snapshots);
  CHECK_EQ(released.snapshot_bytes, before.snapshot_bytes);
  CHECK_EQ(kirino_analysis_clock_snapshot(analysis.get(), &second), KIRINO_OK);
  CHECK(second);
  kirino_clock_snapshot_release(second);
}

void incompatible_requests_do_not_dereference_ts_state() {
  auto analysis = create();
  KirinoSISnapshot *raw = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(analysis.get(), KIRINO_SNAPSHOT_RAW, &raw), KIRINO_UNSUPPORTED);
  CHECK(!raw);
  KirinoRecordingOrigin *origin = nullptr;
  CHECK_EQ(kirino_analysis_recording_origin(analysis.get(), &origin), KIRINO_OK);
  CHECK(origin);
  CHECK(!kirino_recording_origin_view(origin)->media_origin.valid);
  kirino_recording_origin_release(origin);
  KirinoRecordingOriginView origin_view{};
  CHECK_EQ(kirino_analysis_query_recording_origin(analysis.get(), &origin_view), KIRINO_OK);
  CHECK(!origin_view.head_coverage);
  CHECK(!origin_view.media_origin.valid);
  CHECK_EQ(origin_view.state, KIRINO_RECORDING_ORIGIN_UNOBSERVED);
  CHECK_EQ(origin_view.transport.kind, KIRINO_TRANSPORT_MMT);
  KirinoClockSnapshot *clock = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(analysis.get(), &clock), KIRINO_OK);
  CHECK(clock);
  CHECK_EQ(kirino_clock_snapshot_view(clock)->point_count, 0u);
  kirino_clock_snapshot_release(clock);
  KirinoClockPublication *publication = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(analysis.get(), &publication), KIRINO_UNSUPPORTED);
  CHECK(!publication);
  CHECK_EQ(kirino_analysis_set_broadcast(analysis.get(), nullptr, nullptr), KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino_analysis_begin_epoch(analysis.get(), 0, nullptr), KIRINO_UNSUPPORTED);
  KirinoAnalysisConfig c{};
  c.transport = KIRINO_TRANSPORT_MMT;
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 101}};
  KirinoAnalysis *out = nullptr;
  CHECK_EQ(kirino_analysis_create(&c, &out), KIRINO_UNSUPPORTED);
  CHECK(!out);
  c.selection = {};
  c.max_retained_bytes = 128;
  CHECK_EQ(kirino_analysis_create(&c, &out), KIRINO_LIMIT);
  CHECK(!out);
}

using Origin = std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)>;

Origin origin_publication(KirinoAnalysis *a) {
  KirinoRecordingOrigin *p = nullptr;
  CHECK_EQ(kirino_analysis_recording_origin(a, &p), KIRINO_OK);
  CHECK(p);
  return {p, kirino_recording_origin_release};
}

KirinoRecordingOriginView origin_query(const KirinoAnalysis *a) {
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(a, &v), KIRINO_OK);
  return v;
}

KirinoAnalysisConfig continuous_config() {
  KirinoAnalysisConfig c{};
  c.mode = KIRINO_ANALYSIS_CONTINUOUS;
  return c;
}

void mmt_recording_origin_query_reflects_the_reducer() {
  auto a = create(continuous_config());
  const auto v = origin_query(a.get());
  CHECK_EQ(v.state, KIRINO_RECORDING_ORIGIN_UNOBSERVED);
  CHECK_EQ(v.reliability, KIRINO_RECORDING_RELIABILITY_NONE);
  CHECK_EQ(v.transport.kind, KIRINO_TRANSPORT_MMT);
  auto p = origin_publication(a.get());
  const auto *pv = kirino_recording_origin_view(p.get());
  CHECK_EQ(pv->state, v.state);
  CHECK_EQ(pv->reliability, v.reliability);
  CHECK_EQ(pv->reason, v.reason);
  CHECK_EQ(pv->source.value, v.source.value);
  CHECK_EQ(pv->transport.kind, v.transport.kind);
  CHECK_EQ(pv->revision, v.revision);
  CHECK_EQ(pv->origin_identity, v.origin_identity);
  CHECK_EQ(pv->continuity_identity, v.continuity_identity);
  CHECK_EQ(&a->mmt()->recording_origin().view(),
           &std::as_const(*a->mmt()).recording_origin().view());
}

void mmt_seed_before_feed_only() {
  auto c = continuous_config();
  auto producer = create(c);
  auto p = origin_publication(producer.get());
  c.identity = kirino_analysis_identity(producer.get());
  auto consumer = create(c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_OK);
  feed(consumer.get(), recording());
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_INVALID_DATA);
  KirinoAnalysisConfig ts_config{};
  ts_config.identity = c.identity;
  KirinoAnalysis *ts_raw = nullptr;
  CHECK_EQ(kirino_analysis_create(&ts_config, &ts_raw), KIRINO_OK);
  Analysis ts(ts_raw, kirino_analysis_destroy);
  auto ts_publication = origin_publication(ts.get());
  CHECK_EQ(kirino_recording_origin_view(ts_publication.get())->source.value,
           kirino_recording_origin_view(p.get())->source.value);
  auto fresh = create(c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(fresh.get(), ts_publication.get()),
           KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino_analysis_seed_recording_origin(ts.get(), p.get()), KIRINO_UNSUPPORTED);
  auto foreign = create(continuous_config());
  CHECK_EQ(kirino_analysis_seed_recording_origin(foreign.get(), p.get()), KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_analysis_seed_recording_origin(fresh.get(), nullptr), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_analysis_seed_recording_origin(nullptr, p.get()), KIRINO_INVALID_DATA);
}

void mmt_nonzero_epoch_is_head_missing() {
  auto a = create(continuous_config());
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 64, nullptr), KIRINO_OK);
  const auto v = origin_query(a.get());
  CHECK_EQ(v.state, KIRINO_RECORDING_ORIGIN_UNAVAILABLE);
  CHECK(!v.estimated_utc.valid);
  CHECK_EQ(v.reason, KIRINO_RECORDING_REASON_HEAD_MISSING);
  auto head = create(continuous_config());
  CHECK_EQ(kirino_analysis_begin_epoch(head.get(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(origin_query(head.get()).state, KIRINO_RECORDING_ORIGIN_UNOBSERVED);
  CHECK_EQ(origin_query(head.get()).reason, KIRINO_RECORDING_REASON_NONE);
}

kirino::timing::HeadMediaObservation mmt_head(const KirinoRecordingOriginView &v,
                                              KirinoServiceTransportView transport,
                                              std::shared_ptr<const void> owner = {}) {
  return {v.source,           {v.source, 7},         transport, {v.source, 1},   1, 0,
          {100, 10, 0, true}, v.continuity_identity, true,      std::move(owner)};
}

void mmt_recording_origin_keeps_transport_bytes_alive() {
  auto c = continuous_config();
  auto producer = create(c);
  auto &r = producer->mmt()->recording_origin();
  auto bytes = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0x12, 0x34, 0x56});
  std::weak_ptr<std::vector<uint8_t>> weak = bytes;
  KirinoServiceTransportView transport{};
  transport.kind = KIRINO_TRANSPORT_MMT;
  transport.value.mmt.package_id = {bytes->data(), bytes->size()};
  r.observe_head_media(mmt_head(r.view(), transport, bytes));
  bytes.reset();
  CHECK(!weak.expired());
  auto p = origin_publication(producer.get());
  c.identity = kirino_analysis_identity(producer.get());
  auto consumer = create(c);
  CHECK_EQ(kirino_analysis_seed_recording_origin(consumer.get(), p.get()), KIRINO_OK);
  producer.reset();
  const auto *pv = kirino_recording_origin_view(p.get());
  CHECK_EQ(pv->transport.value.mmt.package_id.size, 3u);
  CHECK_EQ(pv->transport.value.mmt.package_id.data[1], 0x34);
  p.reset();
  CHECK(!weak.expired());
  const auto seeded = origin_query(consumer.get());
  CHECK_EQ(seeded.transport.value.mmt.package_id.size, 3u);
  CHECK_EQ(seeded.transport.value.mmt.package_id.data[2], 0x56);
  consumer.reset();
  CHECK(weak.expired());
}

void mmt_recording_origin_rejects_a_head_of_another_transport() {
  auto a = create(continuous_config());
  auto &r = a->mmt()->recording_origin();
  KirinoServiceTransportView ts{};
  ts.kind = KIRINO_TRANSPORT_TS;
  ts.value.ts = {1, 2};
  const auto before = r.view();
  r.observe_head_media(mmt_head(before, ts));
  const auto after = origin_query(a.get());
  CHECK_EQ(after.state, KIRINO_RECORDING_ORIGIN_UNOBSERVED);
  CHECK_EQ(after.transport.kind, KIRINO_TRANSPORT_MMT);
  CHECK(!after.head_coverage);
  CHECK_EQ(after.revision, before.revision);
  KirinoServiceTransportView mmt{};
  mmt.kind = KIRINO_TRANSPORT_MMT;
  r.observe_head_media(mmt_head(before, mmt));
  CHECK(origin_query(a.get()).head_coverage);
  CHECK(origin_query(a.get()).media_origin.valid);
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
  information_only_clock_query_retains_its_actual_observation_without_a_media_origin();
  clock_queries_share_the_actual_snapshot_quota_and_recover_after_release();
  ordinary_udp_exposes_actual_context_in_owned_typed_views();
  ordinary_udp_runner_reports_analysis_without_media_or_restart_claims();
  mixed_carriers_keep_equal_tuple_candidates_ambiguous_and_retire_omitted_packages();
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
  runner_reuses_the_owned_source_without_pinning_prior_observers();
  invalid_tagged_selection_is_rejected_before_acquisition();
  canonical_consumer_latches_an_omission_before_its_first_mpt();
  parser_pressure_does_not_become_a_stale_service_refusal();
  canonical_information_does_not_satisfy_from_unrelated_si();
  canonical_analysis_waits_for_its_own_mpt_and_projects_only_the_selected_service();
  input_only_requests_validate_selection_before_satisfaction();
  runner_parent_admission_preserves_terminal_result_before_backend_creation();
  unsupported_or_cancelled_data_requests_still_return_owned_result();
  runner_waits_for_late_context_within_the_same_physical_read_budget();
  late_context_probe_preserves_cancellation_and_deadline_evidence();
  incompatible_requests_do_not_dereference_ts_state();
  mmt_recording_origin_query_reflects_the_reducer();
  mmt_seed_before_feed_only();
  mmt_nonzero_epoch_is_head_missing();
  mmt_recording_origin_keeps_transport_bytes_alive();
  mmt_recording_origin_rejects_a_head_of_another_transport();
}
