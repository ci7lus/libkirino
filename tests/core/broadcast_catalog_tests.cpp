// SPDX-License-Identifier: MPL-2.0
#include "broadcast_fixture.hpp"
#include "si/si_internal.hpp"
#include "si/si_work.hpp"
#include <iostream>
using namespace broadcast_test;

static void repeated_component_tags_keep_distinct_pids() {
  auto a = analysis();
  KirinoBroadcastLimits limits{};
  limits.max_components = 2;
  auto b = collector(&limits);
  attach(a.get(), b.get());
  Input input;
  input.add(0, pat());
  input.add(0x100, data_pmt(0, 0, 1, 0x40, 0x150));
  input.add(0x100, data_pmt(0, 1, 1, 0x40, 0x151));
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  auto result = snapshot(b.get());
  const auto &view = *kirino_broadcast_snapshot_view(result.get());
  CHECK_EQ(view.service_count, 1);
  CHECK_EQ(view.services[0].component_count, 2);
  CHECK_EQ(view.services[0].components[0].pid, 0x150);
  CHECK_EQ(view.services[0].components[1].pid, 0x151);
  CHECK_EQ(view.services[0].components[0].component_tag, 0x40);
  CHECK_EQ(view.services[0].components[1].component_tag, 0x40);
}

static void repeated_pid_keeps_first_metadata_with_one_component_budget() {
  auto a = analysis();
  KirinoBroadcastLimits limits{};
  limits.max_components = 1;
  auto b = collector(&limits);
  attach(a.get(), b.get());
  Input input;
  input.add(0, pat());
  input.add(0x100, data_pmt(0, 0, 1, 0x40));
  input.add(0x100, data_pmt(0, 1, 1, 0x41));
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  auto result = snapshot(b.get());
  const auto &view = *kirino_broadcast_snapshot_view(result.get());
  CHECK_EQ(view.service_count, 1);
  CHECK_EQ(view.services[0].component_count, 1);
  CHECK_EQ(view.services[0].components[0].component_tag, 0x40);
  CHECK_EQ(view.services[0].components[0].descriptor_count, 2);
  CHECK_EQ(view.services[0].components[0].descriptors[0].bytes[0], 0x40);
}

static void repeated_pid_cannot_add_data_subscription_to_first_video_definition() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input input;
  input.add(0, pat());
  input.add(0x100, section(2, 100, 0, 0, 1, {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 0x50, 0xf0, 0}));
  input.add(0x100, data_pmt(0, 1, 1));
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  CHECK(!a->ts()->broadcast_pids.contains(0x150));
  process(b.get());
  auto result = snapshot(b.get());
  const auto &view = *kirino_broadcast_snapshot_view(result.get());
  CHECK_EQ(view.service_count, 1);
  CHECK_EQ(view.services[0].component_count, 0);
}

static void caption_pes_is_not_collected_as_sections() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input input;
  input.add(0, pat());
  input.add(0x100, section(2, 100, 0, 0, 0,
                           {0xe1, 1,    0xf0, 0,    0x06, 0xe1, 0x30, 0xf0, 8,    0x52, 1,
                            0x30, 0xfd, 3,    0,    8,    0x3d, 0x0d, 0xe1, 0x50, 0xf0, 10,
                            0x52, 1,    0x40, 0xfd, 5,    0,    7,    0x1f, 0xf8, 0}));
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  // Read as sections, this PES prefix is a 445-byte PAT. A short packet leaves
  // it unfinished, so the long packet that follows would report a false gap.
  Bytes short_pes{0, 1, 0xbd, 0, 46};
  short_pes.resize(51, 0x20);
  Bytes long_pes{0, 1, 0xbd, 0x01, 0xf3};
  long_pes.resize(504, 0x20);
  Input captions;
  captions.add(0x130, short_pes);
  captions.add(0x130, long_pes);
  feed(a.get(), captions, input.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK(!a->ts()->broadcast_pids.contains(0x130));
  CHECK(a->ts()->broadcast_pids.contains(0x150));
  auto result = snapshot(b.get());
  const auto &view = *kirino_broadcast_snapshot_view(result.get());
  CHECK_EQ(view.services[0].component_count, 2);
}

static void carousel_section_loss_is_reported_only_for_missing_packets(bool missing_packets) {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input input;
  input.add(0, pat());
  input.add(0x100, data_pmt());
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  Bytes unfinished{0x3c, 0xbf, 0xfd};
  unfinished.resize(183, 0);
  Input carousel;
  auto first = packet(0x150, carousel.cc[0x150]++, true, unfinished);
  carousel.bytes.insert(carousel.bytes.end(), first.begin(), first.end());
  if (missing_packets)
    carousel.cc[0x150] += 5;
  carousel.add(0x150, section(0x3c, 0x1234, 0, 0, 0, {0, 0, 0, 0}));
  feed(a.get(), carousel, input.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state,
           missing_packets ? KIRINO_ACQUISITION_STALE : KIRINO_ACQUISITION_AVAILABLE);
}

static void catalog_complete_current_scope() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt());
  initial.add(0x11, sdt());
  initial.add(0x24, bit());
  feed(a.get(), initial);
  process(b.get());
  auto before = query(b.get());
  CHECK_EQ(before.catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  auto old = snapshot(b.get());
  auto &v = *kirino_broadcast_snapshot_view(old.get());
  CHECK_EQ(v.service_count, 1);
  CHECK_EQ(v.services[0].component_count, 1);
  CHECK_EQ(v.services[0].components[0].component_tag, 0x40);
  CHECK(v.services[0].components[0].bxml.present);
  CHECK(!v.services[0].components[0].bxml.entry_point);
  CHECK_EQ(v.bit_count, 1);
  CHECK_EQ(v.bits[0].original_network_id, 7);
  CHECK_EQ(v.bits[0].broadcasters[0].terrestrial_count, 1);
  CHECK_EQ(v.bits[0].broadcasters[0].terrestrial[0].broadcaster_type, 2);
  CHECK_EQ(v.services[0].components[0].descriptor_count, 2);
  CHECK_EQ(v.services[0].components[0].descriptors[1].tag, 0xfd);
  Input partial;
  partial.cc[0x100] = 1;
  partial.add(0x100, data_pmt(1, 0, 1));
  feed(a.get(), partial, initial.bytes.size());
  process(b.get());
  auto q = query(b.get());
  CHECK_EQ(q.stamp.content_revision, before.stamp.content_revision);
  CHECK_EQ(q.catalog.state, KIRINO_ACQUISITION_PARTIAL);
  auto pending = snapshot(b.get());
  CHECK_EQ(kirino_broadcast_snapshot_view(pending.get())->services, v.services);
  a.reset();
  b.reset();
  CHECK_EQ(v.services[0].components[0].pid, 0x150);
}

static void same_content_has_no_collection_work() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt());
  initial.add(0x11, sdt());
  initial.add(0x24, bit());
  feed(a.get(), initial);
  process(b.get());
  auto old = snapshot(b.get());
  auto before = query(b.get());
  auto counts = kirino::analysis::work_counts;
  uint64_t off = initial.bytes.size();
  for (int n = 0; n < 100; ++n) {
    Input duplicate;
    duplicate.cc[0x100] = uint8_t(n + 1);
    duplicate.add(0x100, data_pmt());
    feed(a.get(), duplicate, off);
    off += duplicate.bytes.size();
    process(b.get());
    auto current = snapshot(b.get());
    CHECK_EQ(kirino_broadcast_snapshot_view(current.get())->services,
             kirino_broadcast_snapshot_view(old.get())->services);
  }
  CHECK_EQ(query(b.get()).stamp.content_revision, before.stamp.content_revision);
  CHECK_EQ(kirino::analysis::work_counts.collection_build, counts.collection_build);
  CHECK_EQ(kirino::analysis::work_counts.parse, counts.parse);
  CHECK_EQ(kirino::analysis::work_counts.index_build, counts.index_build);
}

static void request_scope_is_not_absence() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), 0);
  Input input;
  input.add(0, pat());
  input.add(0x100, data_pmt());
  feed(a.get(), input);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_UNOBSERVED);
  attach(a.get(), b.get());
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_UNOBSERVED);
  KirinoBroadcastDiagnostics d{};
  CHECK_EQ(kirino_broadcast_diagnostics(b.get(), &d), KIRINO_OK);
  CHECK_EQ(d.carousel_sections, 0);
}

static void catalog_membership_and_epoch() {
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  auto b = collector();
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt());
  initial.add(0x11, sdt());
  initial.add(0x24, bit(9));
  feed(a.get(), initial);
  process(b.get());
  auto first = snapshot(b.get());
  auto v = kirino_broadcast_snapshot_view(first.get());
  CHECK_EQ(v->services[0].original_network_id, 7);
  CHECK_EQ(v->bits[0].original_network_id, 9);
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_PARTIAL);
  CHECK(v->services[0].components[0].service.value != 0);
  Input correct;
  correct.cc[0x24] = 1;
  correct.add(0x24, bit());
  feed(a.get(), correct, initial.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  KirinoObservationID next{};
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), 0, &next), KIRINO_OK);
  CHECK_EQ(query(b.get()).stamp.observation.acquisition_epoch, next.acquisition_epoch);
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_UNOBSERVED);
  CHECK_EQ(v->services[0].components[0].pid, 0x150);
}

static void pending_pat_is_not_current_complete() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt());
  initial.add(0x11, sdt());
  initial.add(0x24, bit());
  feed(a.get(), initial);
  process(b.get());
  Input partial;
  partial.cc[0] = 1;
  partial.add(0, section(0, 42, 1, 0, 1, {0, 100, 0xe1, 0}));
  feed(a.get(), partial, initial.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_PARTIAL);
}

static void entry_versions_and_selector_are_distinct() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt_info({0x30, 0x40, 0x28, 0xc0}, 0, {0xab, 1, 0x55}));
  initial.add(0x11, sdt());
  initial.add(0x24, bit());
  feed(a.get(), initial);
  process(b.get());
  auto first = snapshot(b.get());
  auto &service = kirino_broadcast_snapshot_view(first.get())->services[0];
  CHECK_EQ(service.descriptor_count, 1);
  CHECK_EQ(service.descriptors[0].tag, 0xab);
  CHECK_EQ(service.descriptors[0].bytes[0], 0x55);
  auto c = service.components[0];
  CHECK(c.bxml.entry_point);
  CHECK(c.bxml.default_version);
  CHECK(c.bxml.auto_start);
  CHECK_EQ(c.bxml.bml_major_version, 1);
  CHECK_EQ(c.bxml.data_event_id, 2);
  CHECK(c.bxml.event_section);
  CHECK(c.data_content.valid);
  CHECK_EQ(c.data_content.data_component_id, 0x0b);
  CHECK_EQ(c.data_content.entry_component, 0x77);
  CHECK_EQ(c.component_tag, 0x40);
  CHECK_EQ(c.descriptor_count, 3);
  CHECK_EQ(c.descriptors[2].tag, 0xc7);
  Input update;
  update.cc[0x100] = 1;
  update.add(0x100, data_pmt_info({0x30, 0x80, 0, 2, 0, 3, 0, 4, 0, 5, 0x28, 0}, 1));
  feed(a.get(), update, initial.bytes.size());
  process(b.get());
  auto second = snapshot(b.get());
  auto next = kirino_broadcast_snapshot_view(second.get())->services[0].components[0].bxml;
  CHECK(!next.default_version);
  CHECK(next.has_bxml_version);
  CHECK_EQ(next.bml_major_version, 2);
  CHECK_EQ(next.bml_minor_version, 3);
  CHECK_EQ(next.bxml_major_version, 4);
  CHECK_EQ(next.bxml_minor_version, 5);
  CHECK_EQ(c.bxml.bml_major_version, 1);
}

static void broadcast_limit_does_not_fail_si(bool metadata = false) {
  KirinoAnalysisConfig config{};
  config.max_bytes = 1024;
  auto a = analysis(&config);
  KirinoBroadcastLimits limits{};
  limits.max_retained_bytes = metadata ? 64 * 1024 * 1024 : 1024;
  limits.max_metadata_bytes = metadata ? 512 : 8 * 1024 * 1024;
  auto b = collector(&limits);
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt());
  initial.add(0x11, sdt());
  initial.add(0x24, bit());
  feed(a.get(), initial);
  process(b.get());
  KirinoAcquisitionSummary si{};
  CHECK_EQ(kirino_analysis_query(a.get(), &si), KIRINO_OK);
  CHECK_EQ(si.components.state, KIRINO_ACQUISITION_AVAILABLE);
  auto q = query(b.get());
  CHECK_EQ(q.catalog.state, KIRINO_ACQUISITION_STALE);
  CHECK(q.catalog.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK_LE(q.retained_bytes, limits.max_retained_bytes);
}

static void overflow_cannot_publish_pre_gap_completeness() {
  auto a = analysis();
  KirinoBroadcastLimits limits{};
  limits.max_ingress_sections = 4;
  auto b = collector(&limits);
  attach(a.get(), b.get());
  Input initial;
  initial.add(0, pat());
  initial.add(0x100, data_pmt());
  initial.add(0x11, sdt());
  initial.add(0x24, bit());
  initial.add(0x24, bit(9));
  feed(a.get(), initial);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_STALE);
  CHECK_GT(query(b.get()).ingress_gaps, 0);
}

static void additional_service_does_not_change_si_scope() {
  KirinoAnalysisConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  auto a = analysis(&config);
  auto b = collector();
  uint16_t requested = 200;
  KirinoBroadcastRequest request{};
  request.mask = KIRINO_BROADCAST_CATALOG;
  request.services = &requested;
  request.service_count = 1;
  CHECK_EQ(kirino_analysis_set_broadcast(a.get(), b.get(), &request), KIRINO_OK);
  auto other_sdt = sdt();
  other_sdt[12] = 200;
  other_sdt.resize(other_sdt.size() - 4);
  checksum(other_sdt);
  Input first;
  first.add(0, section(0, 42, 0, 0, 0, {0, 100, 0xe1, 0, 0, 200, 0xe1, 1}));
  first.add(0x100, data_pmt());
  first.add(0x11, other_sdt);
  first.add(0x24, bit());
  feed(a.get(), first);
  process(b.get());
  auto other_pmt = data_pmt();
  other_pmt[4] = 200;
  other_pmt.resize(other_pmt.size() - 4);
  checksum(other_pmt);
  Input second;
  second.add(0x101, other_pmt);
  feed(a.get(), second, first.bytes.size());
  process(b.get());
  auto result = snapshot(b.get());
  auto v = kirino_broadcast_snapshot_view(result.get());
  CHECK_EQ(v->service_count, 1);
  CHECK_EQ(v->services[0].service_id, 200);
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  KirinoAcquisitionSummary si{};
  CHECK_EQ(kirino_analysis_query(a.get(), &si), KIRINO_OK);
  CHECK_EQ(si.components.state, KIRINO_ACQUISITION_AVAILABLE);
}

static void next_table_and_empty_complete_roster() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input first;
  first.add(0, pat());
  first.add(0x100, data_pmt());
  first.add(0x11, sdt());
  first.add(0x24, bit());
  feed(a.get(), first);
  process(b.get());
  auto before = query(b.get());
  auto next = data_pmt(1);
  next[5] &= 0xfe;
  next.resize(next.size() - 4);
  checksum(next);
  Input pending;
  pending.cc[0x100] = 1;
  pending.add(0x100, next);
  feed(a.get(), pending, first.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).stamp.content_revision, before.stamp.content_revision);
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  Input empty;
  empty.cc[0x100] = 2;
  empty.add(0x100, section(2, 100, 1, 0, 0, {0xe1, 1, 0xf0, 0}));
  feed(a.get(), empty, uint64_t(first.bytes.size()) + pending.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_ABSENT);
  auto retained = snapshot(b.get());
  attach(a.get(), b.get(), 0);
  process(b.get());
  CHECK_EQ(query(b.get()).requested_mask, 0);
  CHECK_EQ(kirino_broadcast_snapshot_view(retained.get())->service_count, 1);
}

static void opaque_versions_replace_metadata_atomically() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input input;
  uint64_t offset = 0;
  for (uint8_t version : {10, 9, 26, 11, 31, 0}) {
    input.bytes.clear();
    input.add(0, pat(version));
    input.add(0x100, data_pmt(version, 0, 0, uint8_t(0x40 + version)));
    input.add(0x11, sdt(version, {0x0e, uint8_t('A' + version)}));
    input.add(0x24, bit(7, version));
    feed(a.get(), input, offset);
    offset += input.bytes.size();
    process(b.get());
    auto result = snapshot(b.get());
    const auto &v = *kirino_broadcast_snapshot_view(result.get());
    CHECK_EQ(v.service_count, 1u);
    CHECK_EQ(v.services[0].components[0].component_tag, uint8_t(0x40 + version));
  }
  input.bytes.clear();
  input.add(0x100, data_pmt(20, 0, 1, 0x60, 0x150));
  input.add(0x100, data_pmt(3, 1, 1, 0x61, 0x151));
  feed(a.get(), input, offset);
  offset += input.bytes.size();
  process(b.get());
  auto retained = snapshot(b.get());
  CHECK_EQ(kirino_broadcast_snapshot_view(retained.get())->services[0].component_count, 1u);
  input.bytes.clear();
  input.add(0x100, data_pmt(3, 0, 1, 0x62, 0x150));
  feed(a.get(), input, offset);
  process(b.get());
  auto completed = snapshot(b.get());
  const auto &v = *kirino_broadcast_snapshot_view(completed.get());
  CHECK_EQ(v.services[0].component_count, 2u);
  CHECK_EQ(v.services[0].components[0].component_tag, 0x62);
  CHECK_EQ(v.services[0].components[1].component_tag, 0x61);
}

static void process_reports_remaining_ingress() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get());
  Input input;
  input.add(0, pat());
  input.add(0x100, data_pmt());
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  size_t remaining = 99;
  CHECK_EQ(kirino_broadcast_process(b.get(), 1, &remaining), KIRINO_OK);
  CHECK(remaining > 0);
  size_t batches = 1;
  while (remaining) {
    CHECK_EQ(kirino_broadcast_process(b.get(), 1, &remaining), KIRINO_OK);
    CHECK(++batches < 64);
  }
  CHECK(batches >= 4);
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(kirino_broadcast_process(b.get(), 0, nullptr), KIRINO_OK);
}

int main() {
  try {
    process_reports_remaining_ingress();
    opaque_versions_replace_metadata_atomically();
    repeated_component_tags_keep_distinct_pids();
    repeated_pid_keeps_first_metadata_with_one_component_budget();
    repeated_pid_cannot_add_data_subscription_to_first_video_definition();
    caption_pes_is_not_collected_as_sections();
    carousel_section_loss_is_reported_only_for_missing_packets(false);
    carousel_section_loss_is_reported_only_for_missing_packets(true);
    catalog_complete_current_scope();
    same_content_has_no_collection_work();
    request_scope_is_not_absence();
    catalog_membership_and_epoch();
    pending_pat_is_not_current_complete();
    entry_versions_and_selector_are_distinct();
    broadcast_limit_does_not_fail_si();
    broadcast_limit_does_not_fail_si(true);
    overflow_cannot_publish_pre_gap_completeness();
    additional_service_does_not_change_si_scope();
    next_table_and_empty_complete_roster();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  std::cout << "Broadcast catalog checks passed\n";
}
