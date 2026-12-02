// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "demux/mmt_demux.hpp"
#include "dvr/archive.hpp"
#include "dvr/tlv_index.hpp"
#include "input/input_internal.hpp"
#include "kirino/demux.h"
#include "kirino/dvr.h"
#include "mmt/clock.hpp"
#include "mmt/parser.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "timing/mmt_clock_journal.hpp"
#include "timing/mmt_origin_head.hpp"
#include "ts_fixture.hpp"
#include <iostream>
#include <set>
#include <tuple>
using namespace kirino;
using Bytes = std::vector<uint8_t>;

namespace {
void append(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }

constexpr uint64_t anchor_seconds = UINT64_C(2959472702);

Bytes audio_mpt(uint64_t anchor, uint32_t timescale = 60000, uint8_t version = 8, uint32_t mpu = 1,
                uint16_t tag = 0x0110, uint8_t component = 3, std::optional<uint8_t> region = {}) {
  Bytes descriptors;
  mmt_fixture::descriptor(descriptors, 0x8011, {uint8_t(tag >> 8), uint8_t(tag)});
  mmt_fixture::descriptor(descriptors, 0x8014,
                          {0xf3, component, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  if (region)
    mmt_fixture::descriptor(descriptors, 0x8003, {0, 0, 0, 1, 2, *region, 0});
  mmt_fixture::timing_descriptors(descriptors, mpu, timescale, 4, anchor);
  Bytes body{0xfc, 2, 0, 101, 0, 0, 1};
  mmt_fixture::asset(body, 0xf310, "mp4a", descriptors);
  Bytes table{0x20, version};
  mmt_fixture::append_u16(table, body.size());
  append(table, body);
  return mmt_package_fixture::pa(table);
}

Bytes signal(const Bytes &message, uint16_t packet, uint32_t sequence, bool full = false,
             uint8_t address = 1) {
  return mmt_evidence_fixture::compressed(
      1, full ? 0x60 : 0x61, mmt_fixture::signalling_mmtp(sequence, 0, message, packet), address);
}

Bytes headers(uint64_t anchor = (anchor_seconds << 32) | 0x80000000, bool plt = true) {
  Bytes wire;
  if (plt)
    append(wire, signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true));
  append(wire, signal(audio_mpt(anchor), 0x8000, 1, !plt));
  return wire;
}

Bytes media(uint32_t sequence = 1, bool rap = true, uint32_t mpu = 1) {
  return mmt_evidence_fixture::compressed(
      1, 0x61,
      mmt_fixture::mmtp_packet(0xf310, sequence, 100U << 16, rap,
                               mmt_fixture::mpu_payload(mpu, {0x11, 0x22}, 17)));
}

Bytes ntp(uint64_t timestamp, uint8_t control = 0x25, uint8_t sender = 1, bool destination = true,
          uint8_t precision = 0xec) {
  Bytes ip(96);
  ip[0] = 0x60;
  ip[5] = 56;
  ip[6] = 17;
  ip[8] = sender;
  ip[24] = 0xff;
  ip[25] = 2;
  ip[38] = 1;
  ip[39] = destination ? 1 : 2;
  ip[41] = ip[43] = 123;
  ip[45] = 56;
  ip[48] = control;
  ip[51] = precision; // Stratum zero is valid in this broadcast profile.
  for (unsigned i = 0; i < 8; ++i)
    ip[88 + i] = uint8_t(timestamp >> (56 - i * 8));
  input_test::seal_udp_checksums(ip);
  return mmt_fixture::tlv(2, ip);
}

Bytes pf(uint8_t version, uint16_t event, bool empty = false) {
  Bytes wire;
  for (unsigned number = 0; number < 2; ++number) {
    auto message = mmt_fixture::mh_eit_message();
    message[10] = uint8_t(0xc1 | version << 1);
    message[11] = uint8_t(number);
    message[19] = uint8_t(event >> 8);
    message[20] = uint8_t(event);
    if (number || empty)
      message.resize(5 + 14 + 4);
    mmt_information_fixture::seal(message);
    append(wire, signal(message, 0xff02, version * 2 + number));
  }
  return wire;
}

struct Harness {
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity{
      nullptr, kirino_source_identity_release};
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> raw{nullptr,
                                                                          kirino_analysis_destroy};
  mmt::Budget budget;
  std::unique_ptr<mmt::Parser> parser;
  uint64_t offset = 0;

  Harness() {
    KirinoSourceIdentity *id = nullptr;
    CHECK_EQ(kirino_source_identity_create(&id), KIRINO_OK);
    identity.reset(id);
    KirinoAnalysisConfig config{};
    config.identity = id;
    config.transport = KIRINO_TRANSPORT_MMT;
    config.mode = KIRINO_ANALYSIS_CONTINUOUS;
    config.observe_clock = true;
    KirinoAnalysis *analysis = nullptr;
    CHECK_EQ(kirino_analysis_create(&config, &analysis), KIRINO_OK);
    raw.reset(analysis);
    KirinoObservationID observation{};
    CHECK_EQ(next_acquisition(*id, observation), KIRINO_OK);
    parser = std::make_unique<mmt::Parser>(observation, id->catalog, observation.acquisition_epoch,
                                           budget);
  }

  void feed(Bytes wire) {
    input_test::pad_tlv(wire);
    CHECK_EQ(kirino_analysis_feed(raw.get(), wire.data(), wire.size(), offset), KIRINO_OK);
    CHECK_EQ(parser->feed(wire, offset), KIRINO_OK);
    offset += wire.size();
  }

  std::shared_ptr<const mmt::Sample> next() {
    std::shared_ptr<const mmt::Sample> sample;
    const auto status = parser->next(sample);
    if (status != KIRINO_OK)
      throw std::runtime_error("sample status " + std::to_string(status) + " at " +
                               std::to_string(offset));
    return sample;
  }

  std::shared_ptr<const KirinoClockEvidence> bind(const mmt::Sample &s) {
    return raw->mmt()->bind_sample_clock(identity.get(), {s.header, s.configuration, {}}, *parser,
                                         budget);
  }

  std::unique_ptr<KirinoClockSnapshot, decltype(&kirino_clock_snapshot_release)> clock() {
    KirinoClockSnapshot *out = nullptr;
    CHECK_EQ(kirino_analysis_clock_snapshot(raw.get(), &out), KIRINO_OK);
    return {out, kirino_clock_snapshot_release};
  }

  std::unique_ptr<KirinoProgramProjection, decltype(&kirino_program_projection_release)>
  project(const std::shared_ptr<const KirinoClockEvidence> &e,
          std::optional<KirinoClockStamp> supplied = {}) {
    KirinoSISnapshot *si = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(raw.get(), 0, &si), KIRINO_OK);
    std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)> owner(
        si, kirino_si_snapshot_release);
    auto c = clock();
    KirinoProgramProjection *out = nullptr;
    CHECK_EQ(kirino_program_project(si, c.get(), e->point.service,
                                    supplied.value_or(timing::evidence_stamp(e)), &out),
             KIRINO_OK);
    return {out, kirino_program_projection_release};
  }
};

void equivalent_receipts_bind_without_observing_the_used_receipt() {
  Harness h;
  auto initial = headers();
  input_test::pad_tlv(initial);
  CHECK_EQ(h.parser->feed(initial, 0), KIRINO_OK);
  h.offset = initial.size();
  auto repeated = signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 9), 0x8000, 2, true);
  append(repeated, media());
  h.feed(repeated);
  auto sample = h.next();
  auto bound = h.bind(*sample);
  CHECK(bound);
  CHECK_EQ(bound->point.value.mmt.pts.ntp32_32, sample->header.source_timing->ntp);
  const auto &point = bound->point.value.mmt;
  CHECK(point.has_used_receipts);
  CHECK_EQ(point.used_receipts->timestamp.range.begin,
           sample->header.source_timing->timestamp_receipt.range.begin);
  CHECK(point.used_receipts->timestamp.range.begin !=
        point.supporting_receipts->timestamp.range.begin);
  CHECK(!h.clock()->points[0].value.mmt.has_used_receipts);
  for (unsigned changed = 0; changed < 10; ++changed) {
    auto used =
        std::make_shared<mmt::UsedMpuDeclaration>(*sample->header.source_timing->declaration);
    auto &v = used->value;
    switch (changed) {
    case 0:
      ++v.timescale;
      break;
    case 1:
      ++v.timestamp.sequence;
      break;
    case 2:
      ++v.timestamp.ntp;
      break;
    case 3:
      ++v.extended.sequence;
      break;
    case 4:
      ++v.extended.pts_offset_type;
      break;
    case 5:
      ++v.extended.leap_indicator;
      break;
    case 6:
      ++v.extended.decoding_time_offset;
      break;
    case 7:
      ++v.extended.dts_pts_offsets[3];
      break;
    case 8:
      ++v.extended.pts_offsets[3];
      break;
    case 9:
      v.extended.uniform_pts_offsets = false;
      break;
    }
    auto header = sample->header;
    header.source_timing->declaration = used;
    CHECK(!h.raw->mmt()->bind_sample_clock(h.identity.get(), {header, sample->configuration, {}},
                                           *h.parser, h.budget));
  }
}

Bytes declared_audio(std::vector<uint32_t> sequences, bool basic = true, bool extended = true,
                     uint8_t version = 8) {
  Bytes descriptors;
  mmt_fixture::descriptor(descriptors, 0x8011, {1, 0x10});
  mmt_fixture::descriptor(descriptors, 0x8014, {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  for (auto sequence : sequences) {
    Bytes declaration;
    mmt_fixture::timing_descriptors(declaration, sequence, 60000, 4,
                                    ((anchor_seconds + sequence - 1) << 32) | 0x80000000);
    if (basic)
      descriptors.insert(descriptors.end(), declaration.begin(), declaration.begin() + 15);
    if (extended)
      descriptors.insert(descriptors.end(), declaration.begin() + 15, declaration.end());
  }
  Bytes body{0xfc, 2, 0, 101, 0, 0, 1};
  mmt_fixture::asset(body, 0xf310, "mp4a", descriptors);
  Bytes table{0x20, version};
  mmt_fixture::append_u16(table, body.size());
  append(table, body);
  return mmt_package_fixture::pa(table);
}

void split_receipts_and_repeated_overlapping_declarations() {
  Harness split;
  split.feed(signal(declared_audio({1}, false, true), 0x8000, 1, true));
  auto wire = signal(declared_audio({1}, true, true, 9), 0x8000, 2);
  append(wire, media());
  split.feed(wire);
  auto sample = split.next();
  auto bound = split.bind(*sample);
  CHECK(bound);
  CHECK(bound->point.value.mmt.used_receipts->timestamp.range.begin !=
        bound->point.value.mmt.used_receipts->extended_timestamp.range.begin);
  CHECK(bound->point.value.mmt.supporting_receipts->timestamp.range.begin !=
        bound->point.value.mmt.supporting_receipts->extended_timestamp.range.begin);
  Harness repeated;
  wire = headers();
  append(wire, media());
  repeated.feed(wire);
  sample = repeated.next();
  for (uint32_t i = 2; i < 300; ++i) {
    repeated.feed(signal(declared_audio({1, i}, true, true, uint8_t(i & 31)), 0x8000, i));
    CHECK(repeated.bind(*sample));
    const auto history = repeated.clock()->mmt_history;
    CHECK(history->mappings.size() <= 256u);
    CHECK_EQ(std::count_if(history->mappings.begin(), history->mappings.end(),
                           [](const auto &r) { return r->timestamp.sequence == 1; }),
             1);
  }
}

Bytes different_later_au(Bytes message) {
  const Bytes marker{0x80, 0x26};
  auto p = std::search(message.begin(), message.end(), marker.begin(), marker.end());
  CHECK(p != message.end());
  const auto last = size_t(p - message.begin()) + 2 + p[2];
  CHECK(last < message.size());
  message[last] = 1;
  return message;
}

void complete_array_conflict_is_sticky_and_bounded() {
  Harness h;
  auto wire = headers();
  append(wire, ntp(anchor_seconds << 32));
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  auto original = h.bind(*sample);
  CHECK(original);
  auto before = h.clock();
  auto raw_feed = [&](Bytes update) {
    input_test::pad_tlv(update);
    CHECK_EQ(kirino_analysis_feed(h.raw.get(), update.data(), update.size(), h.offset), KIRINO_OK);
    h.offset += update.size();
  };
  raw_feed(signal(different_later_au(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 9)),
                  0x8000, 2));
  CHECK(!h.bind(*sample));
  auto current = h.clock();
  CHECK_EQ(current->mmt_history->conflicts.size(), 1u);
  CHECK_EQ(timing::project_mmt_clock(*original, *current->mmt_history, original->begin_us).reason,
           KIRINO_PROJECTION_CONFLICT);
  CHECK_EQ(timing::project_mmt_clock(*original, *before->mmt_history, original->begin_us).state,
           KIRINO_PROJECTION_KNOWN);
  raw_feed(signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 10), 0x8000, 3));
  CHECK(!h.bind(*sample));
  for (unsigned i = 2; i < 260; ++i) {
    raw_feed(
        signal(audio_mpt((anchor_seconds + i) << 32, 60000, uint8_t(i & 31), i), 0x8000, 2 * i));
    raw_feed(signal(
        different_later_au(audio_mpt((anchor_seconds + i) << 32, 60000, uint8_t((i + 1) & 31), i)),
        0x8000, 2 * i + 1));
  }
  current = h.clock();
  CHECK(current->mmt_history->mappings.size() <= 256u);
  CHECK(current->mmt_history->conflicts.size() <= 256u);
  CHECK(current->view.acquisition.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK(!h.bind(*sample));
}

void flow_before_and_after_declaration_are_scoped() {
  Harness h;
  h.feed(signal(audio_mpt((anchor_seconds << 32) | 0x80000000), 0x8000, 1));
  CHECK(h.clock()->points.empty());
  auto wire = mmt_evidence_fixture::compressed(
      1, 0x60,
      mmt_fixture::mmtp_packet(0xf310, 1, 100U << 16, true,
                               mmt_fixture::mpu_payload(1, {0x11, 0x22})),
      1);
  h.feed(wire);
  auto sample = h.next();
  CHECK(h.bind(*sample));
  h.feed(signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 9), 0x8000, 2, true, 2));
  CHECK(!h.bind(*sample));
}

void preflow_authority_switch_retires_pending_declarations() {
  Harness h;
  h.feed(signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1));
  h.feed(signal(audio_mpt(anchor_seconds << 32), 0x8000, 1));
  const auto old = h.parser->information();
  const auto service = old->inventory->services.front().id;
  CHECK_EQ(old->mpt_evidence.size(), 1u);
  h.feed(signal(mmt_package_fixture::package_list(2, {{101, 0x8001}}), 0, 2));
  CHECK(h.parser->information()->mpt_evidence.empty());
  CHECK_EQ(old->mpt_evidence.size(), 1u);
  CHECK_EQ(old->mpt_evidence.front()->assets.front().timestamps.front().ntp, anchor_seconds << 32);
  CHECK_EQ(h.parser->information()->inventory->services.front().id.value, service.value);
  h.feed(signal(mmt_package_fixture::package_list(3, {{101, 0x8000}}), 0, 3));
  h.feed(signal(audio_mpt((anchor_seconds + 1) << 32, 60000, 9), 0x8000, 2));
  h.feed(mmt_evidence_fixture::compressed(
      1, 0x60,
      mmt_fixture::mmtp_packet(0xf310, 1, 100U << 16, true,
                               mmt_fixture::mpu_payload(1, {0x11, 0x22})),
      1));
  auto sample = h.next();
  CHECK(h.bind(*sample));
  CHECK(h.clock()->mmt_history->conflicts.empty());
}

void independent_configuration_semantics_reject_raw_ahead_changes() {
  Harness h;
  auto wire = headers();
  append(wire, ntp((anchor_seconds - 2) << 32));
  append(wire, pf(3, 0x1234));
  append(wire, ntp((anchor_seconds - 1) << 32));
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  auto original = h.bind(*sample);
  CHECK(original);
  CHECK_EQ(h.project(original)->view.state, KIRINO_PROJECTION_KNOWN);
  auto update_raw = [&](uint8_t version, uint8_t component) {
    auto update =
        signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, version, 1, 0x0110, component),
               0x8000, version);
    input_test::pad_tlv(update);
    CHECK_EQ(kirino_analysis_feed(h.raw.get(), update.data(), update.size(), h.offset), KIRINO_OK);
    h.offset += update.size();
  };
  update_raw(9, 3);
  CHECK(h.bind(*sample));
  CHECK_EQ(h.project(original)->view.state, KIRINO_PROJECTION_KNOWN);
  update_raw(10, 1);
  auto incompatible = h.bind(*sample);
  const auto projected = h.project(original);
  std::cerr << "configuration incompatibleBind=" << bool(incompatible)
            << " oldProjection=" << projected->view.state << '\n';
  CHECK(!incompatible);
  CHECK_EQ(projected->view.state, KIRINO_PROJECTION_STALE);
  CHECK_EQ(projected->view.reason, KIRINO_PROJECTION_FOREIGN_SCOPE);
}

void presentation_region_changes_are_configuration_changes() {
  Harness h;
  auto wire = headers();
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  auto original = h.bind(*sample);
  CHECK(original);
  auto update =
      signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 9, 1, 0x0110, 3, 4), 0x8000, 2);
  input_test::pad_tlv(update);
  CHECK_EQ(kirino_analysis_feed(h.raw.get(), update.data(), update.size(), h.offset), KIRINO_OK);
  const auto incompatible = h.bind(*sample);
  std::cerr << "presentation region incompatibleBind=" << bool(incompatible) << '\n';
  CHECK(!incompatible);
  CHECK_EQ(h.project(original)->view.reason, KIRINO_PROJECTION_FOREIGN_SCOPE);
}

void derived_clocks_do_not_pin_mandatory_configuration_slots() {
  for (bool retain : {false, true}) {
    Harness h;
    std::vector<std::shared_ptr<const KirinoClockEvidence>> held;
    h.feed(headers());
    for (unsigned i = 2; i <= 281; ++i) {
      auto wire = signal(audio_mpt((anchor_seconds + 2 * i) << 32, 60000, uint8_t((i + 8) & 31), i,
                                   uint16_t(0x0110 + i)),
                         0x8000, i + 1);
      append(wire, media(i, true, i));
      input_test::pad_tlv(wire);
      const auto raw = kirino_analysis_feed(h.raw.get(), wire.data(), wire.size(), h.offset);
      const auto status = h.parser->feed(wire, h.offset);
      h.offset += wire.size();
      if (raw != KIRINO_OK || status != KIRINO_OK)
        std::cerr << "configuration pressure retain=" << retain << " update=" << i << " raw=" << raw
                  << " media=" << status << '\n';
      CHECK_EQ(raw, KIRINO_OK);
      CHECK_EQ(status, KIRINO_OK);
      auto sample = h.next();
      auto bound = h.bind(*sample);
      CHECK(bound);
      if (retain) {
        auto child = timing::bind_media_clock(bound, sample->header.pts,
                                              {1, 1000, sample->header.epoch, true},
                                              sample->header.epoch, 55, true);
        CHECK(child);
        held.push_back(std::move(child));
      }
    }
    const auto catalog = h.budget.usage(mmt::StorageKind::catalog);
    CHECK(catalog.objects < 100u);
    const auto index = h.budget.usage(mmt::StorageKind::index);
    CHECK(index.bytes > 0);
    if (retain) {
      CHECK_EQ(held.front()->point.value.mmt.pts.ntp32_32, (anchor_seconds + 4) << 32);
      CHECK_EQ(held.back()->presentation_epoch, 55u);
    }
    held.clear();
    CHECK_EQ(h.budget.usage(mmt::StorageKind::catalog).objects, catalog.objects);
    CHECK_EQ(h.budget.usage(mmt::StorageKind::index).objects, 1u);
    auto pressure = h.budget.reserve(mmt::StorageKind::index,
                                     h.budget.available_bytes(mmt::StorageKind::index));
    auto wire =
        signal(audio_mpt((anchor_seconds + 600) << 32, 60000, 12, 282, 0x0300), 0x8000, 283);
    append(wire, media(282, true, 282));
    h.feed(wire);
    auto next = h.next();
    CHECK(!h.bind(*next));
    CHECK(next->header.source_timing->declaration_limited);
    CHECK(next->header.pts.valid);
    CHECK(next->header.dts.valid);
    CHECK(h.clock()->view.acquisition.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
    pressure.reset();
    CHECK(!h.bind(*next));
    auto recover =
        signal(audio_mpt((anchor_seconds + 602) << 32, 60000, 13, 283, 0x0300), 0x8000, 284);
    append(recover, media(283, true, 283));
    h.feed(recover);
    auto recovered = h.next();
    CHECK(h.bind(*recovered));
    std::cerr << "configuration pressure retain=" << retain
              << " admitted=280 released=1 recovered=1\n";
  }
}

Bytes ambiguous_packages(uint16_t sid) {
  if (sid == 101)
    return signal(mmt_package_fixture::advertised_packages(
                      2, {{{0, 101}, {0, 0x80, 0}}, {{7, 0, 101}, {0, 0x80, 2}}}),
                  0, 2);
  return signal(mmt_package_fixture::advertised_packages(2, {{{0, 101}, {0, 0x80, 0}},
                                                             {{0, uint8_t(sid)}, {0, 0x80, 1}},
                                                             {{7, 0, uint8_t(sid)}, {0, 0x80, 2}}}),
                0, 2);
}

Bytes ambiguous_pf(uint16_t sid, uint8_t version = 3) {
  Bytes wire;
  for (unsigned number = 0; number < 2; ++number) {
    auto message = mmt_fixture::mh_eit_message();
    message[8] = uint8_t(sid >> 8);
    message[9] = uint8_t(sid);
    message[10] = uint8_t(0xc1 | version << 1);
    message[11] = number;
    if (number)
      message.resize(5 + 14 + 4);
    mmt_information_fixture::seal(message);
    append(wire, signal(message, 0xff02, version * 2 + number));
  }
  return wire;
}

void ambiguous_programs_affect_only_eligible_targets() {
  for (unsigned scenario = 0; scenario < 6; ++scenario) {
    Harness h;
    auto wire = headers();
    const auto sid = uint16_t(scenario == 0 ? 102 : 101);
    append(wire, ambiguous_packages(sid));
    if (scenario != 3)
      append(wire, ntp((anchor_seconds - 2) << 32));
    if (scenario != 2)
      append(wire, ambiguous_pf(sid));
    append(wire, ntp((anchor_seconds - 1) << 32));
    append(wire, media());
    if (scenario == 2) {
      append(wire, ambiguous_pf(sid));
      append(wire, ntp((anchor_seconds + 2) << 32));
    }
    h.feed(wire);
    auto sample = h.next();
    auto e = h.bind(*sample);
    CHECK(e);
    if (scenario == 5) {
      auto budget = h.raw->budget();
      const auto usage = budget->usage();
      auto pressure = std::make_unique<analysis::Reservation>(
          budget, analysis::Usage{0, budget->max_parsed - usage.parsed, 0, 0});
      h.feed(ambiguous_pf(sid, 4));
      pressure.reset();
      h.feed(ntp(anchor_seconds << 32));
    }
    if (scenario == 4)
      h.feed(signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 9), 0x8000, 2, true, 2));
    auto p = h.project(e);
    std::cerr << "ambiguity scenario=" << scenario << " state=" << p->view.state
              << " reason=" << p->view.reason << '\n';
    if (scenario == 1)
      CHECK_EQ(p->view.state, KIRINO_PROJECTION_AMBIGUOUS);
    else if (scenario == 4)
      CHECK_EQ(p->view.reason, KIRINO_PROJECTION_FOREIGN_SCOPE);
    else if (scenario == 5)
      CHECK_EQ(p->view.reason, KIRINO_PROJECTION_EVICTED);
    else {
      CHECK_EQ(p->view.state, KIRINO_PROJECTION_UNKNOWN);
      CHECK_EQ(p->view.reason, KIRINO_PROJECTION_NO_PROGRAM);
    }
  }
}

Bytes reordered_video_wire() {
  Bytes descriptors;
  mmt_fixture::descriptor(descriptors, 0x8011, {0, 0});
  Bytes basic;
  mmt_fixture::append_u32(basic, 1);
  mmt_fixture::append_u64(basic, anchor_seconds << 32);
  mmt_fixture::descriptor(descriptors, 0x0001, basic);
  Bytes extended{3};
  mmt_fixture::append_u32(extended, 60000);
  mmt_fixture::append_u16(extended, 1001);
  mmt_fixture::append_u32(extended, 1);
  extended.push_back(0);
  mmt_fixture::append_u16(extended, 0);
  extended.push_back(3);
  for (uint16_t offset : {3003, 0, 0})
    mmt_fixture::append_u16(extended, offset);
  mmt_fixture::descriptor(descriptors, 0x8026, extended);
  Bytes body{0xfc, 2, 0, 101, 0, 0, 1};
  mmt_fixture::asset(body, 0xf300, "hev1", descriptors);
  Bytes table{0x20, 8};
  mmt_fixture::append_u16(table, body.size());
  append(table, body);
  auto wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true);
  append(wire, signal(mmt_package_fixture::pa(table), 0x8000, 1));
  uint32_t sequence = 0;
  for (const Bytes &nal :
       {Bytes{0, 0, 0, 2, 0x46, 1}, Bytes{0, 0, 0, 3, 0x26, 1, 0x80}, Bytes{0, 0, 0, 3, 2, 1, 0x80},
        Bytes{0, 0, 0, 3, 2, 1, 0x80}, Bytes{0, 0, 0, 2, 0x46, 1}}) {
    ++sequence;
    append(wire, mmt_evidence_fixture::compressed(
                     1, 0x61,
                     mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16, sequence == 1,
                                              mmt_fixture::mpu_payload(1, nal))));
  }
  return wire;
}

void actual_5994_reordered_access_units_keep_native_generation() {
  const auto wire = reordered_video_wire();
  Harness h;
  h.feed(wire);
  uint64_t epoch = 0;
  unsigned i = 0;
  for (int64_t pts : {3003, 1001, 2002}) {
    auto sample = h.next();
    auto clock = h.bind(*sample);
    CHECK(clock);
    if (!epoch)
      epoch = sample->header.epoch;
    CHECK_EQ(sample->header.epoch, epoch);
    CHECK_EQ(sample->header.source_timing->pts_offset, pts);
    CHECK_EQ(sample->header.source_timing->dts_offset, int64_t(i) * 1001);
    CHECK_EQ(clock->point.value.mmt.pts.timescale, 60000u);
    CHECK_EQ(clock->point.value.mmt.pts.ticks, pts);
    ++i;
  }
}

void actual_era_rollover_fraction_and_latest_unknown_clock() {
  Harness h;
  auto wire = headers(UINT64_C(0x80000000));
  append(wire, ntp(UINT64_MAX - 1));
  append(wire, ntp(0));
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  auto e = h.bind(*sample);
  CHECK(e);
  auto c = h.clock();
  auto projected = timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us);
  CHECK_EQ(projected.state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(projected.utc_lower.value, INT64_C(2085978496499999));
  CHECK_EQ(e->point.value.mmt.pts.ntp32_32, UINT64_C(0x80000000));
  h.feed(ntp(UINT64_C(1) << 32, 0xe5));
  c = h.clock();
  CHECK_EQ(timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us).state,
           KIRINO_PROJECTION_UNKNOWN);
  Harness regression;
  wire = headers();
  append(wire, ntp((anchor_seconds << 32) | 0x80000000));
  append(wire, ntp((anchor_seconds << 32) | 0x7fffffff));
  append(wire, media());
  regression.feed(wire);
  sample = regression.next();
  e = regression.bind(*sample);
  CHECK(e);
  c = regression.clock();
  CHECK_EQ(timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us).state,
           KIRINO_PROJECTION_AMBIGUOUS);
}

void signed_precision_bounds_and_activation_are_not_exact_time() {
  for (uint8_t precision : {uint8_t(0), uint8_t(0xec), uint8_t(43), uint8_t(127)}) {
    Harness h;
    auto wire = headers();
    append(wire, ntp((anchor_seconds - 2) << 32, 0x25, 1, true, precision));
    append(wire, pf(3, 0x1234));
    append(wire, ntp((anchor_seconds - 1) << 32, 0x25, 1, true, precision));
    append(wire, media());
    h.feed(wire);
    auto sample = h.next();
    auto e = h.bind(*sample);
    CHECK(e);
    auto c = h.clock();
    const auto point = timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us);
    if (precision == 43 || precision == 127) {
      CHECK_EQ(point.state, KIRINO_PROJECTION_UNKNOWN);
      continue;
    }
    CHECK_EQ(point.state, KIRINO_PROJECTION_KNOWN);
    CHECK_EQ(point.utc_upper.value - point.utc_lower.value, precision ? 3 : 2000001);
    auto projection = h.project(e);
    if (precision) {
      CHECK_EQ(projection->view.state, KIRINO_PROJECTION_KNOWN);
      CHECK_EQ(projection->view.lower_utc_witness.value.mmt.precision_log2, -20);
    } else
      CHECK(projection->view.state != KIRINO_PROJECTION_KNOWN);
  }
}

void signalling_completion_brackets_are_after_interleaved_ntp() {
  Harness h;
  auto wire = headers();
  append(wire, ntp((anchor_seconds - 2) << 32));
  auto present = mmt_fixture::mh_eit_message();
  mmt_information_fixture::seal(present);
  append(wire, signal(present, 0xff02, 1));
  auto following = mmt_fixture::mh_eit_message();
  following[11] = 1;
  following.resize(5 + 14 + 4);
  mmt_information_fixture::seal(following);
  const auto split = following.size() / 2;
  append(wire, mmt_evidence_fixture::compressed(
                   1, 0x61,
                   mmt_fixture::signalling_mmtp(
                       2, 0x40, Bytes(following.begin(), following.begin() + split), 0xff02)));
  append(wire, ntp((anchor_seconds - 1) << 32));
  append(wire, mmt_evidence_fixture::compressed(
                   1, 0x61,
                   mmt_fixture::signalling_mmtp(
                       3, 0xc0, Bytes(following.begin() + split, following.end()), 0xff02)));
  append(wire, media());
  append(wire, ntp((anchor_seconds + 2) << 32));
  h.feed(wire);
  auto sample = h.next();
  auto e = h.bind(*sample);
  CHECK(e);
  auto c = h.clock();
  CHECK_EQ(c->mmt_history->programs.size(), 1u);
  const auto &p = *c->mmt_history->programs[0];
  CHECK(p.before && p.after);
  CHECK(p.before->offset > p.offset);
  CHECK(h.project(e)->view.state != KIRINO_PROJECTION_KNOWN);
  auto repeated = pf(3, 0x1234);
  append(repeated, ntp((anchor_seconds + 3) << 32));
  append(repeated, signal(audio_mpt((anchor_seconds + 5) << 32, 60000, 9, 2), 0x8000, 2));
  append(repeated, media(2, true, 2));
  h.feed(repeated);
  auto later = h.next();
  auto bound = h.bind(*later);
  CHECK(bound);
  CHECK_EQ(h.project(bound)->view.state, KIRINO_PROJECTION_KNOWN);

  Harness calendar;
  wire = headers();
  append(wire, ntp((anchor_seconds - 2) << 32));
  auto tot = mmt_fixture::mh_tot_message();
  tot[8] = 0xc0;
  tot[9] = 0x79;
  tot[10] = 0x12;
  tot[11] = 0x45;
  tot[12] = 0x02;
  mmt_information_fixture::seal(tot);
  const auto half = tot.size() / 2;
  append(wire, mmt_evidence_fixture::compressed(
                   1, 0x61,
                   mmt_fixture::signalling_mmtp(1, 0x40, Bytes(tot.begin(), tot.begin() + half),
                                                0xff03)));
  append(wire, ntp((anchor_seconds - 1) << 32));
  append(wire,
         mmt_evidence_fixture::compressed(
             1, 0x61,
             mmt_fixture::signalling_mmtp(2, 0xc0, Bytes(tot.begin() + half, tot.end()), 0xff03)));
  append(wire, ntp((anchor_seconds + 2) << 32));
  append(wire, media());
  calendar.feed(wire);
  sample = calendar.next();
  e = calendar.bind(*sample);
  CHECK(e);
  c = calendar.clock();
  CHECK(c->mmt_history->calendar->before->offset > c->mmt_history->calendar->offset);
  CHECK_EQ(timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us).state,
           KIRINO_PROJECTION_KNOWN);
  // A repeated MH-TOT waits for the next NTP; the checked one still applies.
  auto next_tot = mmt_fixture::mh_tot_message();
  next_tot[8] = 0xc0;
  next_tot[9] = 0x79;
  next_tot[10] = 0x12;
  next_tot[11] = 0x45;
  next_tot[12] = 0x03;
  mmt_information_fixture::seal(next_tot);
  calendar.feed(signal(next_tot, 0xff03, 3));
  c = calendar.clock();
  CHECK_EQ(timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us).state,
           KIRINO_PROJECTION_KNOWN);
}

void complete_empty_partial_and_evicted_programs_remain_distinct() {
  Harness empty;
  auto wire = headers();
  append(wire, ntp((anchor_seconds - 2) << 32));
  append(wire, pf(3, 1, true));
  append(wire, ntp((anchor_seconds - 1) << 32));
  append(wire, media());
  empty.feed(wire);
  auto sample = empty.next();
  auto e = empty.bind(*sample);
  CHECK(e);
  CHECK_EQ(empty.project(e)->view.state, KIRINO_PROJECTION_ABSENT);
  Harness partial;
  wire = headers();
  append(wire, ntp((anchor_seconds - 2) << 32));
  append(wire, pf(3, 1));
  append(wire, ntp((anchor_seconds - 1) << 32));
  append(wire, media());
  partial.feed(wire);
  sample = partial.next();
  e = partial.bind(*sample);
  CHECK(e);
  CHECK_EQ(partial.project(e)->view.state, KIRINO_PROJECTION_KNOWN);
  auto section = mmt_fixture::mh_eit_message();
  section[10] = 0xc9;
  mmt_information_fixture::seal(section);
  // While a new version is collected, the complete published version still
  // projects; the acquisition reports the pending version.
  partial.feed(signal(section, 0xff02, 20));
  auto pending = partial.project(e);
  CHECK_EQ(pending->view.state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(pending->view.present->event_id, 1u);
  CHECK_EQ(pending->view.acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(pending->view.acquisition.reasons, uint32_t(KIRINO_ACQUISITION_REASON_INCOMPLETE));
  Harness evicted;
  wire = headers(((anchor_seconds - 2) << 32) | 0x80000000);
  append(wire, ntp((anchor_seconds - 4) << 32));
  append(wire, pf(3, 1));
  append(wire, ntp((anchor_seconds - 3) << 32));
  append(wire, media());
  evicted.feed(wire);
  sample = evicted.next();
  e = evicted.bind(*sample);
  CHECK(e);
  CHECK_EQ(evicted.project(e)->view.state, KIRINO_PROJECTION_KNOWN);
  evicted.feed(ntp(anchor_seconds << 32));
  for (unsigned i = 0; i < 90; ++i)
    evicted.feed(pf(uint8_t((i + 4) & 31), uint16_t(0x3000 + i)));
  evicted.feed(ntp((anchor_seconds + 1) << 32));
  auto old = evicted.project(e);
  CHECK_EQ(old->view.state, KIRINO_PROJECTION_STALE);
  CHECK_EQ(old->view.reason, KIRINO_PROJECTION_EVICTED);
  wire = signal(audio_mpt((anchor_seconds + 3) << 32, 60000, 9, 2), 0x8000, 2);
  append(wire, media(2, true, 2));
  evicted.feed(wire);
  sample = evicted.next();
  auto current = evicted.bind(*sample);
  CHECK(current);
  auto latest = evicted.project(current);
  CHECK_EQ(latest->view.state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(latest->view.present->event_id, 0x3000u + 89);
}

void actual_binding_and_owner_budget() {
  Harness h;
  auto wire = headers();
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  auto e = h.bind(*sample);
  CHECK(e);
  CHECK(e->point.has_media_binding);
  CHECK(e->point.observation.acquisition_epoch != e->point.media_observation.acquisition_epoch);
  CHECK_EQ(e->point.value.mmt.pts.ntp32_32, (anchor_seconds << 32) | 0x80000000);
  CHECK_EQ(e->point.value.mmt.pts.timescale, 60000u);
  CHECK(e->point.value.mmt.ordinal_qualified);
  auto raw = h.clock();
  CHECK(!raw->view.origin_observed);
  CHECK(!raw->view.recording_origin.media_origin.valid);
  CHECK_EQ(raw->view.points[0].kind, KIRINO_TRANSPORT_MMT);
  CHECK(!raw->view.points[0].stamp.time.valid);
  CHECK(!raw->view.points[0].has_media_binding);
  auto foreign = Harness{};
  CHECK(!h.raw->mmt()->bind_sample_clock(
      foreign.identity.get(), {sample->header, sample->configuration, {}}, *h.parser, h.budget));
  auto foreign_wire = headers();
  append(foreign_wire, media());
  foreign.feed(foreign_wire);
  auto foreign_sample = foreign.next();
  CHECK(!h.raw->mmt()->bind_sample_clock(
      h.identity.get(), {foreign_sample->header, foreign_sample->configuration, {}},
      *foreign.parser, foreign.budget));
  auto header = sample->header;
  ++header.source_timing->timestamp_receipt.range.begin;
  std::shared_ptr<const mmt::Sample> damaged;
  CHECK_EQ(
      mmt::Sample::copy(header, sample->configuration, {sample->payload, {}}, h.budget, damaged),
      KIRINO_OK);
  CHECK(!h.bind(*damaged));
  auto pressure =
      h.budget.reserve(mmt::StorageKind::index, h.budget.available_bytes(mmt::StorageKind::index));
  h.feed(media(2, false));
  auto next = h.next();
  CHECK(!h.bind(*next));
  pressure.reset();
  auto recovered = h.bind(*next);
  CHECK(recovered);
  auto owned =
      timing::bind_media_clock(recovered, next->header.pts, {1, 1000, next->header.epoch, true},
                               next->header.epoch, 55, true);
  CHECK(owned);
  const auto charged = h.budget.usage(mmt::StorageKind::index).bytes;
  h.parser.reset();
  h.raw.reset();
  h.identity.reset();
  sample.reset();
  next.reset();
  e.reset();
  recovered.reset();
  raw.reset();
  CHECK_EQ(owned->point.value.mmt.track.value.mmt.package_id.data[1], 101u);
  CHECK(h.budget.usage(mmt::StorageKind::index).bytes > 0);
  owned.reset();
  damaged.reset();
  CHECK(h.budget.usage(mmt::StorageKind::index).bytes < charged);
}

void head_loss_duplicate_and_real_reacquisition() {
  Harness h;
  auto wire = headers();
  append(wire, media(1, false));
  h.feed(wire);
  auto missing = h.next();
  CHECK(!missing->header.source_timing->ordinal_qualified);
  CHECK(!h.bind(*missing));
  CHECK(!missing->header.pts.valid);
  CHECK(!missing->header.dts.valid);
  h.feed(media(2));
  auto head = h.next();
  CHECK(h.bind(*head));
  CHECK_EQ(head->header.source_timing->access_unit_index, 0u);
  CHECK(head->header.pts.valid);
  CHECK(head->header.discontinuity);
  auto duplicate = media(2);
  append(duplicate, media(3, false));
  h.feed(duplicate);
  auto second = h.next();
  CHECK_EQ(second->header.source_timing->access_unit_index, 1u);
  CHECK(h.bind(*second));
  CHECK(second->header.pts.valid);
  CHECK(!second->header.discontinuity);
  // Packet 4 is lost, so the unit counted as index 2 may really be index 3:
  // its descriptor time is withheld rather than inferred.
  h.feed(media(5, false));
  auto gap = h.next();
  CHECK(!gap->header.source_timing->ordinal_qualified);
  CHECK(!h.bind(*gap));
  CHECK(!gap->header.pts.valid);
  CHECK(!gap->header.dts.valid);
  CHECK(gap->header.discontinuity);
  h.feed(media(6));
  auto reacquired = h.next();
  CHECK(h.bind(*reacquired));
  CHECK_EQ(reacquired->header.source_timing->access_unit_index, 0u);
  CHECK(reacquired->header.pts.valid);
  CHECK(reacquired->header.discontinuity);
  CHECK(!h.bind(*head));
  CHECK(head->header.source_timing->ordinal_qualified);
  CHECK_EQ(head->header.source_timing->access_unit_index, 0u);
}

// Each MPU is declared a second before the previous one, so every head starts
// a new epoch and run; a unit is also lost in each. Packets keep owning closed
// runs well past the bounded inventory without ending playback.
void frequent_head_loss_outlives_the_closed_run_inventory() {
  auto wire = headers();
  uint32_t sequence = 1;
  for (unsigned cycle = 0; cycle < 300; ++cycle) {
    const uint32_t mpu = cycle + 2;
    append(wire, signal(audio_mpt(((anchor_seconds - cycle) << 32) | 0x80000000, 60000,
                                  uint8_t(9 + cycle), mpu),
                        0x8000, cycle + 2));
    append(wire, media(sequence, true, mpu));
    append(wire, media(sequence + 2, false, mpu));
    sequence += 3;
  }
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  std::vector<std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>> held;
  std::set<uint64_t> runs;
  KirinoPacket *raw_packet = nullptr;
  KirinoStatus status;
  while ((status = kirino_demux_next(opened, &raw_packet)) == KIRINO_OK) {
    held.emplace_back(raw_packet, kirino_packet_release);
    const auto &view = *kirino_packet_view(raw_packet);
    const auto *run = kirino_packet_run(raw_packet);
    CHECK(run);
    runs.insert(run->run_id);
    if (!view.random_access) {
      CHECK(!view.pts.valid);
      CHECK(!view.dts.valid);
      CHECK(view.discontinuity);
    } else
      CHECK(view.pts.valid);
  }
  CHECK_EQ(status, KIRINO_END);
  CHECK_EQ(held.size(), 600u);
  CHECK(runs.size() > 256u);
  CHECK(kirino_demux_run_count(opened) <= 256u);
  // The oldest run left the inventory but stays closed and owned by its packet.
  const auto *oldest = kirino_packet_run(held.front().get());
  CHECK_EQ(oldest->run_id, *runs.begin());
  KirinoDemuxRunBufferInfo info{};
  CHECK_EQ(kirino_demux_run_buffer_info(opened, oldest->run_id, &info), KIRINO_OK);
  CHECK(info.input_closed);
  CHECK_EQ(kirino_demux_seal_run(opened, oldest->run_id), KIRINO_OK);
  CHECK_EQ(kirino_demux_seal_run(opened, *runs.rbegin() + 1), KIRINO_INVALID_DATA);
  size_t ends = 0;
  KirinoDemuxRunEnd end{};
  while (kirino_demux_poll_run_end(opened, &end) == KIRINO_OK)
    ++ends;
  CHECK_EQ(ends, runs.size());
}

void current_roster_and_no_plt_authority() {
  Harness h;
  auto wire = headers((anchor_seconds << 32), false);
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  CHECK(h.bind(*sample));
  h.feed(signal(audio_mpt(anchor_seconds << 32, 90000, 9), 0x8000, 2));
  CHECK(!h.bind(*sample));
  Harness route;
  auto initial = headers();
  append(initial, media());
  route.feed(initial);
  auto old = route.next();
  CHECK(route.bind(*old));
  route.feed(signal(audio_mpt(anchor_seconds << 32, 60000, 9), 0x8000, 2, true, 2));
  CHECK(!route.bind(*old));
}

void optional_clock_refusal_recovers_without_pinning_catalog_history() {
  Harness h;
  auto wire = headers();
  append(wire, media());
  h.feed(wire);
  auto sample = h.next();
  CHECK(h.bind(*sample));
  auto budget = h.raw->budget();
  const auto usage = budget->usage();
  auto pressure = std::make_unique<analysis::Reservation>(
      budget, analysis::Usage{0, budget->max_parsed - usage.parsed, 0, 0});
  auto update = ntp((anchor_seconds - 2) << 32);
  append(update, pf(3, 0x1234));
  append(update, ntp((anchor_seconds - 1) << 32));
  append(update, media(2, false));
  h.feed(update);
  auto next = h.next();
  CHECK(h.bind(*next));
  KirinoAcquisitionSummary summary{};
  CHECK_EQ(kirino_analysis_query(h.raw.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.terminal_status, KIRINO_OK);
  CHECK(summary.clock_mapping.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  pressure.reset();
  h.feed(ntp(anchor_seconds << 32));
  auto e = h.bind(*next);
  CHECK(e);
  auto p = h.project(e);
  CHECK(p->view.state != KIRINO_PROJECTION_KNOWN);
  auto retained = h.clock();
  for (unsigned i = 0; i < 90; ++i) {
    auto pair = pf(uint8_t((i + 4) & 31), uint16_t(0x2000 + i));
    h.feed(pair);
    CHECK(h.budget.usage(mmt::StorageKind::catalog).objects < 100u);
    CHECK_EQ(kirino_analysis_query(h.raw.get(), &summary), KIRINO_OK);
    CHECK_EQ(summary.inventory.state, KIRINO_ACQUISITION_AVAILABLE);
    CHECK_EQ(summary.events.state, KIRINO_ACQUISITION_AVAILABLE);
  }
  CHECK(retained->view.point_count);
  CHECK_EQ(retained->view.points[0].value.mmt.pts.timescale, 60000u);
  CHECK_EQ(kirino_analysis_query(h.raw.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.terminal_status, KIRINO_OK);
}

void origin_requires_the_actual_initial_component_head() {
  for (unsigned mode = 0; mode < 4; ++mode) {
    auto wire = headers();
    if (mode == 1)
      append(wire, media(1, false));
    append(wire, media(mode == 1 ? 2 : 1));
    append(wire, ntp(anchor_seconds << 32));
    input_test::pad_tlv(wire);
    if (mode == 2)
      wire.insert(wire.begin(), 64, 0xaa);
    if (mode == 3) {
      auto before_configuration = mmt_evidence_fixture::compressed(
          1, 0x60,
          mmt_fixture::mmtp_packet(0xf310, 77, 100U << 16, false,
                                   mmt_fixture::mpu_payload(1, {0x11, 0x22})));
      before_configuration.insert(before_configuration.end(), wire.begin(), wire.end());
      wire = std::move(before_configuration);
    }
    fixture::MemorySource memory(wire);
    if (mode == 2)
      memory.position = 64;
    auto source = memory.source();
    KirinoDemux *opened = nullptr;
    CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
    std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened,
                                                                        kirino_demux_destroy);
    KirinoPacket *raw_packet = nullptr;
    CHECK_EQ(kirino_demux_next(opened, &raw_packet), KIRINO_OK);
    std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> packet(raw_packet,
                                                                           kirino_packet_release);
    if (mode == 1) {
      CHECK(!kirino_packet_clock_stamp(raw_packet).evidence);
      packet.reset();
      CHECK_EQ(kirino_demux_next(opened, &raw_packet), KIRINO_OK);
      packet.reset(raw_packet);
    }
    CHECK(kirino_packet_clock_stamp(raw_packet).evidence);
    KirinoClockPublication *raw_publication = nullptr;
    CHECK_EQ(kirino_demux_clock_publication(opened, &raw_publication), KIRINO_OK);
    std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)>
        publication(raw_publication, kirino_clock_publication_release);
    const auto *origin = kirino_clock_publication_recording_origin(raw_publication);
    if (mode == 2) {
      CHECK(!origin->head_coverage);
      CHECK(!origin->estimated_utc.valid);
    } else {
      CHECK(origin->head_coverage);
      CHECK(origin->estimated_utc.valid);
    }
    KirinoRecordingTimeInfo duration{};
    CHECK_EQ(kirino_demux_time_info(opened, &duration), KIRINO_UNSUPPORTED);
    CHECK(!duration.duration.valid);
    CHECK(!duration.complete_input);
    demux.reset();
    packet.reset();
    CHECK_EQ(origin->transport.value.mmt.package_id.data[1], 101u);
  }
  Harness unknown;
  auto wire = mmt_evidence_fixture::compressed(
      1, 0x60,
      mmt_fixture::mmtp_packet(0xf310, 77, 100U << 16, false,
                               mmt_fixture::mpu_payload(1, {0x11, 0x22})));
  append(wire, headers());
  append(wire, media());
  unknown.feed(wire);
  auto s = unknown.next();
  CHECK(unknown.bind(*s));
  CHECK(!s->header.source_timing->initial_media_head);
}

// A lost unit keeps the native epoch: the pre-loss stamp still projects, and
// only the recording estimate degrades.
void loss_without_a_new_bound_stamp_preserves_only_estimate() {
  auto wire = headers();
  append(wire, media());
  append(wire, ntp(anchor_seconds << 32));
  append(wire, mmt_fixture::tlv(0xff, Bytes(2048, 0xff)));
  append(wire, media(3, false));
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> first(packet,
                                                                        kirino_packet_release);
  auto stamp = kirino_packet_clock_stamp(packet);
  CHECK(stamp.evidence);
  KirinoClockPublication *published = nullptr;
  CHECK_EQ(kirino_demux_clock_publication(opened, &published), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> before(
      published, kirino_clock_publication_release);
  const auto origin = *kirino_clock_publication_recording_origin(published);
  CHECK(origin.estimated_utc.valid);
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> second(packet,
                                                                         kirino_packet_release);
  CHECK(!kirino_packet_clock_stamp(packet).evidence);
  CHECK_EQ(kirino_packet_view(packet)->epoch, stamp.native_epoch);
  CHECK_EQ(kirino_demux_clock_publication(opened, &published), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> after(
      published, kirino_clock_publication_release);
  const auto *degraded = kirino_clock_publication_recording_origin(published);
  CHECK_EQ(degraded->estimated_utc.value, origin.estimated_utc.value);
  CHECK(!degraded->lower_utc.valid);
  CHECK_EQ(degraded->precision, KIRINO_RECORDING_PRECISION_DEGRADED);
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_demux_analysis_snapshot(opened, 0, &si), KIRINO_OK);
  std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)> information(
      si, kirino_si_snapshot_release);
  KirinoProgramProjection *projected = nullptr;
  CHECK_EQ(kirino_program_project_publication(
               si, published, kirino_packet_view(first.get())->service, stamp, &projected),
           KIRINO_OK);
  CHECK(kirino_program_projection_view(projected)->reason != KIRINO_PROJECTION_FOREIGN_SCOPE);
  kirino_program_projection_release(projected);
  demux.reset();
  before.reset();
  first.reset();
  second.reset();
  information.reset();
  CHECK_EQ(degraded->transport.value.mmt.package_id.data[1], 101u);
}

Bytes filler(size_t size = 4096) { return mmt_fixture::tlv(0xff, Bytes(size, 0xff)); }

Bytes mpt(uint32_t mpu, uint64_t seconds, uint8_t version) {
  return signal(audio_mpt((seconds << 32) | 0x80000000, 60000, version, mpu), 0x8000, version);
}

using Analysis = std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)>;
using Origin = std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)>;

// One demux over its own memory source; workers of one recording share the source identity.
struct Worker {
  std::unique_ptr<fixture::MemorySource> memory;
  KirinoSource source{};
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input{nullptr,
                                                                      kirino_input_release};
  Analysis analysis{nullptr, kirino_analysis_destroy};
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux{nullptr,
                                                                      kirino_demux_destroy};

  Worker(Bytes wire, KirinoSourceIdentity *identity, bool assume = false,
         const KirinoRecordingOrigin *seed = nullptr, std::optional<KirinoServiceID> selected = {},
         std::optional<int64_t> timeline = {}) {
    input_test::pad_tlv(wire);
    memory = std::make_unique<fixture::MemorySource>(wire);
    source = memory->source();
    KirinoInputConfig input_config{};
    input_config.identity = identity;
    KirinoInput *in = nullptr;
    CHECK_EQ(kirino_input_create(&source, &input_config, &in), KIRINO_OK);
    input.reset(in);
    KirinoAnalysisConfig config{};
    config.identity = identity;
    config.transport = KIRINO_TRANSPORT_MMT;
    config.mode = KIRINO_ANALYSIS_CONTINUOUS;
    config.observe_clock = true;
    config.assume_origin_continuity = assume;
    KirinoAnalysis *a = nullptr;
    CHECK_EQ(kirino_analysis_create(&config, &a), KIRINO_OK);
    analysis.reset(a);
    if (seed)
      CHECK_EQ(kirino_analysis_seed_recording_origin(a, seed), KIRINO_OK);
    // A small recovery window lets the byte seek begin exactly at the later part.
    KirinoDemuxConfig demux_config{};
    demux_config.observer = a;
    demux_config.max_recovery_bytes = 8192;
    if (timeline) {
      demux_config.has_mmt_timeline_origin = true;
      demux_config.mmt_timeline_origin_us = *timeline;
    }
    if (selected) {
      demux_config.selection.kind = KIRINO_SERVICE_CANONICAL;
      demux_config.selection.value.canonical = *selected;
    }
    KirinoDemux *d = nullptr;
    CHECK_EQ(kirino_demux_open_input(in, &demux_config, &d, nullptr), KIRINO_OK);
    demux.reset(d);
  }

  void next() {
    KirinoPacket *p = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &p), KIRINO_OK);
    kirino_packet_release(p);
  }

  void seek(uint64_t begin) {
    KirinoByteSeekResult r{};
    CHECK_EQ(kirino_demux_seek_byte(demux.get(), begin + 4096, &r), KIRINO_OK);
    CHECK_EQ(r.seek_offset, begin);
  }

  KirinoRecordingOriginView origin() const {
    KirinoRecordingOriginView v{};
    CHECK_EQ(kirino_analysis_query_recording_origin(analysis.get(), &v), KIRINO_OK);
    return v;
  }

  Origin publication() const {
    KirinoRecordingOrigin *p = nullptr;
    CHECK_EQ(kirino_analysis_recording_origin(analysis.get(), &p), KIRINO_OK);
    return {p, kirino_recording_origin_release};
  }
};

std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> source_identity() {
  KirinoSourceIdentity *id = nullptr;
  CHECK_EQ(kirino_source_identity_create(&id), KIRINO_OK);
  return {id, kirino_source_identity_release};
}

Bytes video_head();

void dvr_live_origin_bridge_preserves_known_head(size_t leading_prefix = 0) {
  auto wire = headers();
  wire.insert(wire.begin(), leading_prefix, 0);
  append(wire, ntp(anchor_seconds << 32));
  append(wire, media());
  append(wire, filler());
  for (unsigned i = 0; i < 6; ++i)
    append(wire, filler(32768));
  const auto later = wire.size();
  append(wire, signal(audio_mpt(((anchor_seconds + 1) << 32) | 0x80000000, 60000, 9, 2), 0x8000, 2,
                      true));
  append(wire, ntp((anchor_seconds + 1) << 32));
  append(wire, media(2, true, 2));
  append(wire, filler());
  auto id = source_identity();
  Worker live(wire, id.get(), false, nullptr, {}, int64_t(anchor_seconds) * 1000000 - 2000000);
  live.next();
  auto raw_origin = live.publication();
  CHECK(raw_origin->view.estimated_utc.valid);
  CHECK(raw_origin->view.head_coverage);
  CHECK_EQ(raw_origin->view.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK(raw_origin->mmt_head);
  CHECK(raw_origin->mmt_head->native_head);
  CHECK_EQ(raw_origin->mmt_head->coverage_begin, leading_prefix);
  Worker same_source_seed(wire, id.get(), false, raw_origin.get(), {},
                          int64_t(anchor_seconds) * 1000000 - 2000000);
  same_source_seed.next();
  auto same_source_publication = same_source_seed.publication();
  CHECK_EQ(same_source_publication->mmt_head.get(), raw_origin->mmt_head.get());
  CHECK_EQ(same_source_publication->mmt_head->observation.acquisition_epoch,
           raw_origin->mmt_head->observation.acquisition_epoch);
  KirinoDVRLimits limits{};
  limits.max_past_bytes = 65536;
  limits.max_future_bytes = 0;
  limits.max_index_bytes = 1 << 20;
  limits.max_index_entries = 256;
  limits.max_bootstrap_bytes = 65536;
  limits.max_readers = 4;
  limits.max_reader_bytes = 65536;
  limits.max_jobs = 1;
  limits.max_export_pin_bytes = 65536;
  limits.max_writer_queue_bytes = 65536;
  limits.max_snapshot_bytes = 65536;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&limits, &limits.max_total_bytes, nullptr),
           KIRINO_OK);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  auto owner = std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)>(d, kirino_dvr_release);
  CHECK_EQ(kirino_dvr_bind_source(d, kirino_source_identity_id(id.get()), 1, 1, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_feed(d, wire.data(), wire.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  CHECK_GT(d->read_begin(), raw_origin->view.first_anchor_offset);
  const kirino::dvr::TLVIndex::Point *point = nullptr;
  for (const auto &p : d->tlv_index()->points())
    if (p.begin + leading_prefix >= later && p.playback_accessible() && p.bootstrap)
      point = &p;
  CHECK(point);
  auto position = d->tlv_index()->position(*point);
  KirinoDVRReaderResult receipt{};
  CHECK_EQ(kirino_dvr_reader_create(d, &position, &receipt, nullptr), KIRINO_OK);
  auto reader = std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)>(
      receipt.reader, kirino_dvr_reader_release);
  CHECK(reader);
  CHECK_GT(receipt.clock.bootstrap_begin, 0u);
  const auto fresh = [&] {
    KirinoAnalysisConfig ac{};
    ac.identity = kirino_dvr_identity(d);
    ac.transport = KIRINO_TRANSPORT_MMT;
    ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
    ac.observe_clock = true;
    KirinoAnalysis *a = nullptr;
    CHECK_EQ(kirino_analysis_create(&ac, &a), KIRINO_OK);
    return Analysis(a, kirino_analysis_destroy);
  };
  auto other_wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true, 2);
  append(other_wire, signal(audio_mpt((anchor_seconds << 32) | 0x80000000), 0x8000, 1, false, 2));
  append(other_wire, ntp(anchor_seconds << 32, 0x25, 2));
  append(other_wire, media());
  append(other_wire, filler());
  Worker other_flow(other_wire, id.get());
  other_flow.next();
  auto foreign_flow = other_flow.publication();
  CHECK(foreign_flow->view.estimated_utc.valid);
  {
    KirinoDVR *lag = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &lag, nullptr), KIRINO_OK);
    auto lag_owner =
        std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)>(lag, kirino_dvr_release);
    CHECK_EQ(kirino_dvr_bind_source(lag, kirino_source_identity_id(id.get()), 1, 1, nullptr),
             KIRINO_OK);
    const auto partial = raw_origin->mmt_head->coverage_end - 1;
    CHECK(partial < wire.size());
    CHECK_EQ(kirino_dvr_feed(lag, wire.data(), partial, 0, nullptr), KIRINO_OK);
    const kirino::dvr::TLVIndex::Point *first = nullptr;
    for (const auto &p : lag->tlv_index()->points())
      if (p.playback_accessible() && p.bootstrap)
        first = &p;
    CHECK(first);
    auto p = lag->tlv_index()->position(*first);
    KirinoDVRReaderResult rr{};
    CHECK_EQ(kirino_dvr_reader_create(lag, &p, &rr, nullptr), KIRINO_OK);
    auto r = std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)>(
        rr.reader, kirino_dvr_reader_release);
    KirinoAnalysisConfig ac{};
    ac.identity = kirino_dvr_identity(lag);
    ac.transport = KIRINO_TRANSPORT_MMT;
    ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
    ac.observe_clock = true;
    KirinoAnalysis *a = nullptr;
    CHECK_EQ(kirino_analysis_create(&ac, &a), KIRINO_OK);
    Analysis pending(a, kirino_analysis_destroy);
    CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(r.get(), a, raw_origin.get(), 1, 1),
             KIRINO_AGAIN);
    const auto catchup = std::min<size_t>(wire.size(), partial + 8192);
    CHECK_EQ(kirino_dvr_feed(lag, wire.data() + partial, catchup - partial, partial, nullptr),
             KIRINO_OK);
    CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(r.get(), a, raw_origin.get(), 1, 1),
             KIRINO_OK);
  }
  {
    auto different_prefix = wire;
    different_prefix.insert(different_prefix.begin(), 0);
    Worker other_head(different_prefix, id.get(), false, nullptr, {},
                      int64_t(anchor_seconds) * 1000000 - 2000000);
    other_head.next();
    auto other_origin = other_head.publication();
    CHECK(other_origin->view.estimated_utc.valid);
    CHECK(other_origin->mmt_head);
    CHECK_EQ(other_origin->mmt_head->coverage_begin, leading_prefix + 1);
    auto mismatch = fresh();
    CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), mismatch.get(),
                                                          other_origin.get(), 1, 1),
             KIRINO_AGAIN);
  }
  auto analysis = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), analysis.get(),
                                                        foreign_flow.get(), 1, 1),
           leading_prefix ? KIRINO_AGAIN : KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_analysis_seed_recording_origin(analysis.get(), raw_origin.get()),
           KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), analysis.get(),
                                                        raw_origin.get(), 2, 1),
           KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), analysis.get(),
                                                        raw_origin.get(), 1, 2),
           KIRINO_SOURCE_CHANGED);
  auto fed = fresh();
  auto padding = filler(16);
  CHECK_EQ(kirino_analysis_feed(fed.get(), padding.data(), padding.size(), 0), KIRINO_OK);
  CHECK_EQ(
      kirino_dvr_reader_seed_live_recording_origin(reader.get(), fed.get(), raw_origin.get(), 1, 1),
      KIRINO_INVALID_DATA);
  auto limited = fresh();
  const auto handle_limit = limited->mmt()->budget()->max_handles;
  limited->mmt()->budget()->max_handles = 0;
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), limited.get(),
                                                        raw_origin.get(), 1, 1),
           KIRINO_LIMIT);
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), analysis.get(),
                                                        raw_origin.get(), 1, 1),
           KIRINO_OK);
  const auto used = analysis->mmt()->budget()->usage().storage;
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), analysis.get(),
                                                        raw_origin.get(), 1, 1),
           KIRINO_OK);
  CHECK_EQ(analysis->mmt()->budget()->usage().storage, used);
  const auto decode = [&](Analysis &state, int mismatch) {
    KirinoDVRReaderResult rr{};
    CHECK_EQ(kirino_dvr_reader_create(d, &position, &rr, nullptr), KIRINO_OK);
    auto r = std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)>(
        rr.reader, kirino_dvr_reader_release);
    std::unique_ptr<fixture::MemorySource> replacement;
    auto source = kirino_dvr_reader_source(r.get());
    if (mismatch == 2) {
      replacement = std::make_unique<fixture::MemorySource>(other_wire);
      source = replacement->source();
    }
    KirinoInputConfig ic{};
    ic.identity = kirino_dvr_identity(d);
    KirinoInput *in = nullptr;
    CHECK_EQ(kirino_input_create(&source, &ic, &in), KIRINO_OK);
    auto input =
        std::unique_ptr<KirinoInput, decltype(&kirino_input_release)>(in, kirino_input_release);
    KirinoDemuxConfig dc{};
    dc.observer = state.get();
    if (!mismatch)
      dc.dvr_clock = &rr.clock;
    else {
      dc.has_mmt_timeline_origin = true;
      dc.mmt_timeline_origin_us = rr.clock.tlv.timeline_origin_us + (mismatch == 1 ? 1000000 : 0);
    }
    KirinoDemux *demux = nullptr;
    const auto opened_status = kirino_demux_open_input(in, &dc, &demux, nullptr);
    if (opened_status != KIRINO_OK)
      std::cerr << "bridge open mismatch=" << mismatch << " status=" << opened_status << '\n';
    CHECK_EQ(opened_status, KIRINO_OK);
    auto opened =
        std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>(demux, kirino_demux_destroy);
    size_t packet_count = 0;
    for (unsigned i = 0; i < 16; ++i) {
      KirinoPacket *packet = nullptr;
      auto status = kirino_demux_next(demux, &packet);
      if (packet) {
        ++packet_count;
        kirino_packet_release(packet);
      }
      if (status == KIRINO_END)
        break;
      CHECK(status == KIRINO_OK || status == KIRINO_AGAIN);
    }
    CHECK_GT(packet_count, 0u);
    KirinoRecordingOrigin *result = nullptr;
    CHECK_EQ(kirino_analysis_recording_origin(state.get(), &result), KIRINO_OK);
    return Origin(result, kirino_recording_origin_release);
  };
  auto wrong = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), wrong.get(), raw_origin.get(),
                                                        1, 1),
           KIRINO_OK);
  auto rejected = decode(wrong, 1);
  CHECK(!rejected->view.estimated_utc.valid);
  auto changed = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), changed.get(),
                                                        raw_origin.get(), 1, 1),
           KIRINO_OK);
  auto changed_result = decode(changed, 2);
  CHECK(!changed_result->mmt_head);
  CHECK(changed_result->view.origin_identity != d->normalization_observation.acquisition_epoch);
  limited->mmt()->budget()->max_handles = handle_limit;
  auto unseeded = decode(limited, 0);
  CHECK(!unseeded->view.estimated_utc.valid);
  auto result = decode(analysis, 0);
  CHECK(result->view.estimated_utc.valid);
  CHECK_EQ(result->view.estimated_utc.value, raw_origin->view.estimated_utc.value);
  CHECK_EQ(result->view.source.value, kirino_source_identity_id(kirino_dvr_identity(d)).value);
  CHECK_EQ(result->view.service.value, receipt.clock.service.value);
  const auto expected = raw_origin->view.media_origin.value +
                        raw_origin->mmt_head->timeline_origin_us -
                        receipt.clock.tlv.timeline_origin_us;
  CHECK_EQ(result->view.media_origin.value, expected);
  CHECK(expected != raw_origin->view.media_origin.value);
  CHECK(result->mmt_head);
  CHECK(!result->mmt_head->native_head);
  auto continuation = fresh();
  CHECK_EQ(kirino_analysis_seed_recording_origin(continuation.get(), result.get()), KIRINO_OK);
  auto continued = decode(continuation, 0);
  CHECK_EQ(continued->view.origin_identity, result->view.origin_identity);
  CHECK_EQ(continued->view.estimated_utc.value, result->view.estimated_utc.value);
  Worker seeded_again(wire, kirino_dvr_identity(d), false, result.get());
  seeded_again.next();
  auto seeded_publication = seeded_again.publication();
  CHECK(seeded_publication->mmt_head);
  CHECK(!seeded_publication->mmt_head->native_head);
  kirino_recording_origin_retain(result.get());
  Origin retained(result.get(), kirino_recording_origin_release);
  kirino_recording_origin_retain(raw_origin.get());
  Origin prior_raw(raw_origin.get(), kirino_recording_origin_release);
  d->tlv_index()->trim(wire.size());
  auto missing = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), missing.get(),
                                                        raw_origin.get(), 1, 1),
           KIRINO_AGAIN);
  d->tlv_index()->gap(wire.size());
  auto boundary = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), boundary.get(),
                                                        raw_origin.get(), 1, 1),
           KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_dvr_clear(d, true, nullptr), KIRINO_OK);
  auto stale = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), stale.get(), raw_origin.get(),
                                                        1, 1),
           KIRINO_SOURCE_CHANGED);
  auto source = kirino_dvr_reader_source(reader.get());
  source.cancel(source.context);
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(reader.get(), stale.get(), raw_origin.get(),
                                                        1, 1),
           KIRINO_CANCELLED);
  reader.reset();
  live.demux.reset();
  live.analysis.reset();
  raw_origin.reset();
  CHECK(retained->view.estimated_utc.valid);
  CHECK_EQ(retained->view.transport.value.mmt.package_id.data[1], 101u);
  CHECK_EQ(kirino_dvr_restart_bound(d, kirino_source_identity_id(id.get()), 2, 2, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_feed(d, wire.data(), wire.size(), 0, nullptr), KIRINO_OK);
  const kirino::dvr::TLVIndex::Point *new_point = nullptr;
  for (const auto &p : d->tlv_index()->points())
    if (p.playback_accessible() && p.bootstrap)
      new_point = &p;
  CHECK(new_point);
  auto new_position = d->tlv_index()->position(*new_point);
  KirinoDVRReaderResult new_receipt{};
  CHECK_EQ(kirino_dvr_reader_create(d, &new_position, &new_receipt, nullptr), KIRINO_OK);
  auto new_reader = std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)>(
      new_receipt.reader, kirino_dvr_reader_release);
  auto new_analysis = fresh();
  CHECK_EQ(kirino_dvr_reader_seed_live_recording_origin(new_reader.get(), new_analysis.get(),
                                                        prior_raw.get(), 1, 1),
           KIRINO_SOURCE_CHANGED);
  prior_raw.reset();
  CHECK(retained->view.estimated_utc.valid);
  CHECK_EQ(retained->view.transport.value.mmt.package_id.data[1], 101u);
}

void origin_seed_waits_for_the_selected_service() {
  auto id = source_identity();
  auto wire = headers();
  append(wire, media());
  append(wire, filler());
  Worker producer(wire, id.get());
  producer.next();
  auto seed = producer.publication();
  const auto expected = seed->view;
  CHECK(expected.media_origin.valid);
  const auto make = [&](std::optional<KirinoServiceID> selected) {
    KirinoAnalysisConfig config{};
    config.identity = id.get();
    config.transport = KIRINO_TRANSPORT_MMT;
    config.mode = KIRINO_ANALYSIS_CONTINUOUS;
    config.observe_clock = true;
    if (selected) {
      config.selection.kind = KIRINO_SERVICE_CANONICAL;
      config.selection.value.canonical = *selected;
    }
    KirinoAnalysis *raw = nullptr;
    CHECK_EQ(kirino_analysis_create(&config, &raw), KIRINO_OK);
    return Analysis(raw, kirino_analysis_destroy);
  };
  auto other_wire = signal(mmt_package_fixture::video_mpt(102), 0x8000, 1, true);
  append(other_wire, filler());
  auto other = make(std::nullopt);
  input_test::pad_tlv(other_wire);
  CHECK_EQ(kirino_analysis_feed(other.get(), other_wire.data(), other_wire.size(), 0), KIRINO_OK);
  KirinoAcquisitionSummary other_summary{};
  CHECK_EQ(kirino_analysis_query(other.get(), &other_summary), KIRINO_OK);
  KirinoSISnapshot *other_snapshot = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(other.get(), 0, &other_snapshot), KIRINO_OK);
  CHECK(kirino_si_snapshot_view(other_snapshot)->service_count);
  const auto wrong = kirino_si_snapshot_view(other_snapshot)->services[0].id;
  kirino_si_snapshot_release(other_snapshot);
  CHECK(wrong.value != expected.service.value);
  auto explicit_wrong = make(wrong);
  CHECK_EQ(kirino_analysis_seed_recording_origin(explicit_wrong.get(), seed.get()),
           KIRINO_INVALID_DATA);
  KirinoRecordingOriginView view{};
  CHECK_EQ(kirino_analysis_query_recording_origin(explicit_wrong.get(), &view), KIRINO_OK);
  CHECK(!view.media_origin.valid);
  for (bool matches : {false, true}) {
    auto automatic = make(std::nullopt);
    CHECK_EQ(kirino_analysis_seed_recording_origin(automatic.get(), seed.get()), KIRINO_OK);
    CHECK_EQ(kirino_analysis_query_recording_origin(automatic.get(), &view), KIRINO_OK);
    CHECK(!view.media_origin.valid);
    CHECK(!view.estimated_utc.valid);
    auto current =
        matches ? headers() : signal(mmt_package_fixture::video_mpt(102), 0x8000, 1, true);
    input_test::pad_tlv(current);
    CHECK_EQ(kirino_analysis_feed(automatic.get(), current.data(), current.size(), 0), KIRINO_OK);
    CHECK_EQ(kirino_analysis_query_recording_origin(automatic.get(), &view), KIRINO_OK);
    CHECK(!view.media_origin.valid); // Automatic SI does not select a playback service.
    append(current, matches ? media() : video_head());
    append(current, filler());
    Worker consumer(current, id.get(), false, seed.get());
    const auto confirmed = consumer.origin();
    CHECK_EQ(confirmed.media_origin.valid, matches);
    if (matches) {
      CHECK_EQ(confirmed.origin_identity, expected.origin_identity);
      CHECK_EQ(confirmed.media_origin.value, expected.media_origin.value);
    }
    CHECK_EQ(kirino_analysis_seed_recording_origin(automatic.get(), seed.get()),
             KIRINO_INVALID_DATA);
  }
  auto multiple =
      signal(mmt_package_fixture::package_list(1, {{101, 0x8000}, {102, 0x8001}}), 0, 1, true);
  append(multiple, signal(audio_mpt((anchor_seconds << 32) | 0x80000000), 0x8000, 1));
  append(multiple, signal(mmt_package_fixture::video_mpt(102), 0x8001, 1));
  append(multiple, video_head());
  append(multiple, filler());
  Worker selected_other(multiple, id.get(), false, seed.get(), wrong);
  CHECK(!selected_other.origin().media_origin.valid);
  CHECK(!selected_other.origin().estimated_utc.valid);
  KirinoClockPublication *clock = nullptr;
  CHECK_EQ(kirino_demux_clock_publication(selected_other.demux.get(), &clock), KIRINO_OK);
  CHECK(!kirino_clock_publication_recording_origin(clock)->media_origin.valid);
  kirino_clock_publication_release(clock);
  for (bool changed_package : {false, true}) {
    Origin forged(new KirinoRecordingOrigin, kirino_recording_origin_release);
    forged->view = expected;
    forged->transport_owner = seed->transport_owner;
    auto package = std::make_shared<Bytes>(Bytes{0, 102});
    if (changed_package) {
      forged->view.transport.value.mmt.package_id = {package->data(), package->size()};
      forged->transport_owner = package;
    } else
      forged->view.transport.value.mmt.context.value.hcfb_cid = 2;
    auto current = headers();
    append(current, media());
    append(current, filler());
    Worker consumer(current, id.get(), false, forged.get());
    CHECK(!consumer.origin().media_origin.valid);
  }
}

// The head (one media sample, no NTP) and the later part that a byte seek reaches.
struct SeekWire {
  Bytes head, later;
};
enum class Later { plain, unknown_first, discontinuity };

SeekWire seek_wire(Later kind = Later::plain, bool head_ntp = false) {
  SeekWire w;
  w.head = headers();
  if (head_ntp)
    append(w.head, ntp(anchor_seconds << 32));
  append(w.head, media(1));
  append(w.head, filler());
  append(w.later, signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 2, true));
  append(w.later, mpt(2, anchor_seconds + 5, 9));
  // The later samples are access units of one MPU. The track configuration
  // ignores MPU timestamps, but in this fixture the TLV parser marks the first
  // sample of an MPU named only by an updated MPT as discontinuous, which
  // starts a new native epoch: a break in the interval.
  switch (kind) {
  case Later::plain:
    append(w.later, ntp((anchor_seconds + 4) << 32));
    append(w.later, media(2, true, 2));
    append(w.later, media(3, false, 2));
    break;
  case Later::unknown_first:
    // The first sample is read before the NTP arrives; a later NTP widens the third sample's range.
    append(w.later, media(2, true, 2));
    append(w.later, filler(2048));
    append(w.later, ntp((anchor_seconds + 4) << 32));
    append(w.later, media(3, false, 2));
    append(w.later, filler(2048));
    append(w.later, ntp((anchor_seconds + 6) << 32, 0x25, 1, true, 0));
    append(w.later, media(4, false, 2));
    break;
  case Later::discontinuity:
    // Packet 3 is lost before the NTP, so the media time after it is not continuous with the origin.
    append(w.later, media(2, true, 2));
    append(w.later, media(4, false, 2));
    append(w.later, filler(2048));
    append(w.later, ntp((anchor_seconds + 4) << 32));
    append(w.later, media(5, true, 2));
    break;
  }
  append(w.later, filler(8192));
  return w;
}

Bytes joined(const SeekWire &w) {
  auto out = w.head;
  append(out, w.later);
  return out;
}

KirinoRecordingOriginView contiguous_head_estimate() {
  auto id = source_identity();
  Worker c(joined(seek_wire(Later::plain, true)), id.get());
  c.next();
  const auto v = c.origin();
  CHECK_EQ(v.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK_EQ(v.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  return v;
}

// The first worker reads only the head and publishes a media origin without an estimate.
Origin head_only_publication(KirinoSourceIdentity *id, const SeekWire &w) {
  Worker first(w.head, id);
  first.next();
  auto p = first.publication();
  const auto &v = *kirino_recording_origin_view(p.get());
  CHECK(v.media_origin.valid);
  CHECK(v.head_coverage);
  CHECK(!v.estimated_utc.valid);
  return p;
}

KirinoRecordingOriginView seek_after_seed(Later kind, bool assume, bool read_head,
                                          unsigned reads = 2) {
  auto id = source_identity();
  const auto w = seek_wire(kind);
  auto seed = head_only_publication(id.get(), w);
  Worker second(joined(w), id.get(), assume, seed.get());
  if (read_head) {
    second.next();
    const auto partial = second.origin();
    CHECK(partial.reason != KIRINO_RECORDING_REASON_CONFLICT);
    CHECK(!partial.estimated_utc.valid);
  }
  second.seek(w.head.size());
  for (unsigned i = 0; i < reads; ++i) {
    second.next();
    // The first sample after the seek is read before any NTP receipt.
    if (kind == Later::unknown_first && !i) {
      const auto before = second.origin();
      CHECK(!before.estimated_utc.valid);
      CHECK(before.state != KIRINO_RECORDING_ORIGIN_ESTIMATED);
    }
  }
  const auto v = second.origin();
  CHECK(v.reason != KIRINO_RECORDING_REASON_CONFLICT);
  return v;
}

void check_matches(const KirinoRecordingOriginView &s, const KirinoRecordingOriginView &c) {
  CHECK_EQ(s.state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
  CHECK_EQ(s.precision, KIRINO_RECORDING_PRECISION_BOUNDED);
  CHECK_EQ(s.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  CHECK(s.estimated_utc.valid && c.estimated_utc.valid);
  CHECK_EQ(s.estimated_utc.value, c.estimated_utc.value);
  CHECK_EQ(s.lower_utc.value, c.lower_utc.value);
  CHECK_EQ(s.upper_utc.value, c.upper_utc.value);
}

// Values fixed from the same input before the analysis took over the head estimate.
void head_ntp_after_head_sample_resolves() {
  auto wire = headers();
  append(wire, media());
  append(wire, filler(2048));
  append(wire, ntp(anchor_seconds << 32));
  append(wire, media(2, false));
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *raw_packet = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &raw_packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> head(raw_packet,
                                                                       kirino_packet_release);
  const auto *evidence = kirino_packet_clock_stamp(raw_packet).evidence;
  CHECK(evidence);
  const auto *root = std::get<std::shared_ptr<const timing::MMTClockRoot>>(evidence->source).get();
  {
    KirinoClockPublication *early = nullptr;
    CHECK_EQ(kirino_demux_clock_publication(opened, &early), KIRINO_OK);
    const auto pending = *kirino_clock_publication_recording_origin(early);
    kirino_clock_publication_release(early);
    CHECK(pending.head_coverage);
    CHECK(!pending.estimated_utc.valid);
  }
  CHECK_EQ(kirino_demux_next(opened, &raw_packet), KIRINO_OK);
  kirino_packet_release(raw_packet);
  KirinoClockPublication *raw_publication = nullptr;
  CHECK_EQ(kirino_demux_clock_publication(opened, &raw_publication), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> publication(
      raw_publication, kirino_clock_publication_release);
  KirinoClockSnapshot *raw_snapshot = nullptr;
  CHECK_EQ(kirino_demux_clock_snapshot(opened, &raw_snapshot), KIRINO_OK);
  std::unique_ptr<KirinoClockSnapshot, decltype(&kirino_clock_snapshot_release)> snapshot(
      raw_snapshot, kirino_clock_snapshot_release);
  CHECK(kirino_clock_snapshot_view(raw_snapshot)->origin_observed);
  CHECK_EQ(raw_publication->recording_origin_owner.get(), static_cast<const void *>(root));
  CHECK_EQ(raw_snapshot->recording_origin_owner.get(), static_cast<const void *>(root));
  for (const auto *o : {kirino_clock_publication_recording_origin(raw_publication),
                        &kirino_clock_snapshot_view(raw_snapshot)->recording_origin}) {
    CHECK_EQ(o->state, KIRINO_RECORDING_ORIGIN_ESTIMATED);
    CHECK_EQ(o->precision, KIRINO_RECORDING_PRECISION_BOUNDED);
    CHECK_EQ(o->reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
    CHECK_EQ(o->reason, KIRINO_RECORDING_REASON_NONE);
    CHECK_EQ(o->lower_utc.value, INT64_C(750483902499999));
    CHECK_EQ(o->upper_utc.value, INT64_C(750483902500002));
    CHECK_EQ(o->estimated_utc.value, INT64_C(750483902500000));
    CHECK_EQ(o->lower_utc.timescale, 1000000);
    CHECK_EQ(o->anchor_resolution.value, 1);
    CHECK_EQ(o->anchor_resolution.timescale, 1000000);
    CHECK(o->media_origin.valid);
    CHECK_EQ(o->media_origin.value, 0);
    CHECK(o->head_coverage);
    CHECK_EQ(o->transport.kind, KIRINO_TRANSPORT_MMT);
    CHECK_EQ(o->transport.value.mmt.package_id.size, 2u);
    CHECK_EQ(static_cast<const void *>(o->transport.value.mmt.package_id.data),
             static_cast<const void *>(root->package.data()));
  }
  // The bytes the views point to outlive the demux, its analysis and the packets.
  demux.reset();
  head.reset();
  CHECK_EQ(kirino_clock_publication_recording_origin(raw_publication)
               ->transport.value.mmt.package_id.data[1],
           101u);
  CHECK_EQ(kirino_clock_snapshot_view(raw_snapshot)
               ->recording_origin.transport.value.mmt.package_id.data[1],
           101u);
}

void submicrosecond_heads_choose_the_exact_earliest_component() {
  Bytes body{0xfc, 2, 0, 101, 0, 0, 2};
  for (unsigned component = 0; component < 2; ++component) {
    Bytes descriptors;
    mmt_fixture::descriptor(descriptors, 0x8011, {1, uint8_t(0x10 + component)});
    mmt_fixture::descriptor(descriptors, 0x8014,
                            {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
    Bytes basic;
    mmt_fixture::append_u32(basic, 1);
    mmt_fixture::append_u64(basic, anchor_seconds << 32);
    mmt_fixture::descriptor(descriptors, 1, basic);
    Bytes extended{3};
    mmt_fixture::append_u32(extended, component ? 6000000 : 3000000);
    mmt_fixture::append_u16(extended, 0);
    mmt_fixture::append_u32(extended, 1);
    extended.push_back(0);
    mmt_fixture::append_u16(extended, 0);
    extended.push_back(2);
    mmt_fixture::append_u16(extended, component ? 1 : 2);
    mmt_fixture::append_u16(extended, component ? 0 : 1);
    mmt_fixture::descriptor(descriptors, 0x8026, extended);
    mmt_fixture::asset(body, uint16_t(0xf310 + component), "mp4a", descriptors);
  }
  Bytes table{0x20, 8};
  mmt_fixture::append_u16(table, body.size());
  append(table, body);
  auto wire = signal(mmt_package_fixture::pa(table), 0x8000, 1, true);
  append(wire, ntp(anchor_seconds << 32));
  append(wire, media());
  const auto later_offset = wire.size();
  append(wire, mmt_evidence_fixture::compressed(
                   1, 0x61,
                   mmt_fixture::mmtp_packet(0xf311, 1, 100U << 16, true,
                                            mmt_fixture::mpu_payload(1, {0x11, 0x22}))));
  append(wire, filler());
  auto id = source_identity();
  Worker worker(wire, id.get());
  auto identities = std::make_shared<catalog::Identities>(kirino_source_identity_id(id.get()));
  mmt::Parser parser({kirino_source_identity_id(id.get()), 1}, identities, 1, mmt::Budget{});
  CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  const auto head = [&] {
    std::shared_ptr<const mmt::Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_OK);
    CHECK(sample->header.source_timing);
    const auto &header = sample->header;
    const auto point = mmt::native_presentation_point(*header.source_timing);
    const auto declared = mmt::declared_head(header);
    CHECK(point);
    CHECK(declared);
    CHECK_EQ(point->ntp, anchor_seconds << 32);
    return std::tuple{header.pts, point->ticks, *declared};
  };
  const auto [first_pts, first_offset, first_head] = head();
  CHECK_EQ(first_pts.value, 2);
  CHECK_EQ(first_pts.timescale, 3000000);
  CHECK_EQ(first_offset, 2);
  CHECK_EQ(first_head.seconds, 0);
  CHECK_EQ(first_head.numerator * 3000000, first_head.denominator);
  worker.next();
  CHECK(!worker.origin().media_origin.valid);
  const auto [next_pts, next_offset, next_head] = head();
  CHECK_EQ(next_pts.value, 1);
  CHECK_EQ(next_pts.timescale, 6000000);
  CHECK_EQ(next_offset, 1);
  CHECK_EQ(next_head.seconds, 0);
  CHECK_EQ(next_head.numerator, 0u);
  CHECK_GT(mmt::compare_heads(first_head, next_head), 0);
  worker.next();
  const auto origin = worker.origin();
  CHECK(origin.head_coverage);
  CHECK_EQ(origin.media_origin.value, 0);
  CHECK_EQ(origin.first_anchor_offset, later_offset);
  CHECK_EQ(origin.anchor_resolution.value, 2);
  CHECK(origin.lower_utc.valid && origin.upper_utc.valid);
  CHECK(origin.upper_utc.value - origin.lower_utc.value >= 5);
  CHECK_EQ(origin.lower_utc.value, 750483901999998);
  CHECK_EQ(origin.upper_utc.value, 750483902000003);
  CHECK_EQ(origin.estimated_utc.value, 750483902000000);
}

void head_metadata_limit_preserves_media_delivery() {
  auto wire = headers();
  append(wire, media());
  append(wire, media(2, false));
  append(wire, filler());
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoInput *raw = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(raw, kirino_input_release);
  CHECK_EQ(kirino_input_probe(input.get()), KIRINO_OK);
  mmt::Budget budget;
  KirinoDemuxConfig config{};
  config.inspection = KIRINO_INSPECTION_PLAYBACK;
  demux::MMTDemux demux(*input, config, budget);
  CHECK_EQ(demux.initialize(), KIRINO_OK);
  auto pressure =
      budget.reserve(mmt::StorageKind::index, budget.available_bytes(mmt::StorageKind::index));
  KirinoPacket *packet = nullptr;
  CHECK_EQ(demux.next(&packet), KIRINO_OK);
  CHECK(kirino_packet_view(packet)->payload_size > 0);
  kirino_packet_release(packet);
  KirinoRecordingOriginView origin{};
  CHECK_EQ(kirino_analysis_query_recording_origin(demux.analysis(), &origin), KIRINO_OK);
  CHECK_EQ(origin.reason, KIRINO_RECORDING_REASON_LIMIT);
  CHECK(!origin.media_origin.valid);
  pressure.reset();
  CHECK_EQ(demux.next(&packet), KIRINO_OK);
  kirino_packet_release(packet);
  CHECK_EQ(kirino_analysis_query_recording_origin(demux.analysis(), &origin), KIRINO_OK);
  CHECK(!origin.media_origin.valid);
}

void declared_minimum_head_preserves_real_sample_stamp() {
  auto id = source_identity();
  auto wire = reordered_video_wire();
  append(wire, ntp(anchor_seconds << 32));
  append(wire, filler());
  Worker worker(wire, id.get());
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(worker.demux.get(), &packet), KIRINO_OK);
  const auto stamp = kirino_packet_clock_stamp(packet);
  CHECK(stamp.evidence);
  CHECK_EQ(stamp.evidence->point.value.mmt.pts.ticks, 3003);
  CHECK_EQ(kirino_packet_view(packet)->pts.value, 0);
  const auto origin = worker.origin();
  CHECK(origin.head_coverage);
  CHECK(origin.media_origin.valid);
  CHECK_EQ(origin.media_origin.value, -33367);
  CHECK_EQ(origin.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  CHECK(origin.estimated_utc.valid);
  CHECK_EQ(origin.first_anchor_offset, stamp.evidence->point.physical_offset);
  kirino_packet_release(packet);
}

void loss_after_the_first_sample_rejects_late_head_utc() {
  auto wire = headers();
  append(wire, media());
  append(wire, filler(2048));
  append(wire, media(3, false));
  append(wire, ntp(anchor_seconds << 32));
  append(wire, filler());
  auto id = source_identity();
  Worker worker(wire, id.get());
  worker.next();
  CHECK(worker.origin().media_origin.valid);
  CHECK(!worker.origin().estimated_utc.valid);
  worker.next();
  const auto origin = worker.origin();
  CHECK(!origin.estimated_utc.valid);
  CHECK_EQ(origin.reason, KIRINO_RECORDING_REASON_CONTINUITY_LOST);
}

void seeded_seek_matches_contiguous_head_estimate() {
  check_matches(seek_after_seed(Later::plain, true, false), contiguous_head_estimate());
}

void head_seed_roundtrip_preserves_both_anchor_bounds_and_transport_owner() {
  auto id = source_identity();
  const auto wire = seek_wire(Later::plain, true);
  Origin seed(nullptr, kirino_recording_origin_release);
  {
    Worker producer(joined(wire), id.get());
    producer.next();
    seed = producer.publication();
    CHECK_EQ(seed->view.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
    CHECK_EQ(seed->anchor_utc_upper.value - seed->anchor_utc.value, 3);
  }
  Worker consumer(joined(wire), id.get(), false, seed.get());
  auto copied = consumer.publication();
  CHECK_EQ(copied->view.origin_identity, seed->view.origin_identity);
  CHECK_EQ(copied->view.continuity_identity, seed->view.continuity_identity);
  CHECK_EQ(copied->view.first_anchor_offset, seed->view.first_anchor_offset);
  CHECK_EQ(copied->anchor_utc.value, seed->anchor_utc.value);
  CHECK_EQ(copied->anchor_utc_upper.value, seed->anchor_utc_upper.value);
  CHECK_EQ(copied->established_lower.value, seed->established_lower.value);
  CHECK_EQ(copied->established_upper.value, seed->established_upper.value);
  CHECK_EQ(copied->transport_owner.get(), seed->transport_owner.get());
  CHECK_EQ(copied->view.transport.value.mmt.package_id.data[1], 101);
}

void repeated_native_seeks_preserve_the_origin_and_asymmetric_anchor() {
  auto id = source_identity();
  const auto wire = seek_wire(Later::plain);
  auto seed = head_only_publication(id.get(), wire);
  Worker worker(joined(wire), id.get(), true, seed.get());
  worker.seek(wire.head.size());
  worker.next();
  worker.next();
  const auto first = worker.origin();
  CHECK_EQ(first.reliability, KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED);
  auto established = worker.publication();
  CHECK(established->assumed_anchor_utc.valid && established->assumed_anchor_utc_upper.valid);
  CHECK_EQ(established->assumed_anchor_utc_upper.value - established->assumed_anchor_utc.value, 3);
  worker.seek(wire.head.size());
  worker.next();
  worker.next();
  const auto second = worker.origin();
  CHECK_EQ(second.origin_identity, first.origin_identity);
  CHECK_EQ(second.media_origin.value, first.media_origin.value);
  CHECK_EQ(second.estimated_utc.value, first.estimated_utc.value);
  CHECK_EQ(second.lower_utc.value, first.lower_utc.value);
  CHECK_EQ(second.upper_utc.value, first.upper_utc.value);
  Worker reopened(joined(wire), id.get(), true, established.get());
  reopened.seek(wire.head.size());
  reopened.next();
  reopened.next();
  const auto third = reopened.origin();
  CHECK_EQ(third.origin_identity, first.origin_identity);
  CHECK_EQ(third.estimated_utc.value, first.estimated_utc.value);
  auto roundtrip = reopened.publication();
  CHECK_EQ(roundtrip->assumed_anchor_utc.value, established->assumed_anchor_utc.value);
  CHECK_EQ(roundtrip->assumed_anchor_utc_upper.value, established->assumed_anchor_utc_upper.value);
  CHECK_EQ(roundtrip->assumed_anchor_offset, established->assumed_anchor_offset);
  CHECK_EQ(roundtrip->established_lower.value, established->established_lower.value);
  CHECK_EQ(roundtrip->established_upper.value, established->established_upper.value);
}

void seeded_worker_complete_one_track_head_does_not_conflict() {
  check_matches(seek_after_seed(Later::plain, true, true), contiguous_head_estimate());
}

// One MPT with a video and an audio asset of the selected service. The audio
// MPU starts 0.1 s after the video one, so the video head is the media origin.
constexpr uint64_t video_anchor = (anchor_seconds << 32) | 0x80000000,
                   audio_anchor = (anchor_seconds << 32) | 0x9999999a;

Bytes av_mpt(uint64_t video, uint64_t audio, uint8_t version, uint32_t mpu) {
  Bytes video_descriptors;
  mmt_fixture::descriptor(video_descriptors, 0x8011, {0, 0});
  mmt_fixture::timing_descriptors(video_descriptors, mpu, 60000, 4, video);
  Bytes audio_descriptors;
  mmt_fixture::descriptor(audio_descriptors, 0x8011, {0x01, 0x10});
  mmt_fixture::descriptor(audio_descriptors, 0x8014,
                          {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  mmt_fixture::timing_descriptors(audio_descriptors, mpu, 60000, 4, audio);
  Bytes body{0xfc, 2, 0, 101, 0, 0, 2};
  mmt_fixture::asset(body, 0xf300, "hev1", video_descriptors);
  mmt_fixture::asset(body, 0xf310, "mp4a", audio_descriptors);
  Bytes table{0x20, version};
  mmt_fixture::append_u16(table, body.size());
  append(table, body);
  return signal(mmt_package_fixture::pa(table), 0x8000, version);
}

// The first video access unit of MPU 1: a delimiter and an IDR slice, closed by
// the next unit's delimiter.
Bytes video_head() {
  Bytes wire;
  uint32_t sequence = 0;
  for (const Bytes &nal :
       {Bytes{0, 0, 0, 2, 0x46, 1}, Bytes{0, 0, 0, 3, 0x26, 1, 0xac}, Bytes{0, 0, 0, 2, 0x46, 1}}) {
    ++sequence;
    append(wire, mmt_evidence_fixture::compressed(
                     1, 0x61,
                     mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16, sequence == 1,
                                              mmt_fixture::mpu_payload(1, nal))));
  }
  return wire;
}

// A programme boundary that removes another asset leaves the remaining track
// on its timeline: the native epoch does not advance for the removal alone.
void removing_another_asset_keeps_the_native_epoch() {
  auto wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true);
  append(wire, av_mpt(video_anchor, audio_anchor, 8, 1));
  append(wire, media(1));
  append(wire, video_head());
  append(wire, signal(audio_mpt(audio_anchor, 60000, 9), 0x8000, 9));
  append(wire, filler(2048));
  append(wire, media(2, false));
  append(wire, filler());
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> first(packet,
                                                                        kirino_packet_release);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> second(nullptr,
                                                                         kirino_packet_release);
  // The removed video asset's incomplete unit is not delivered.
  do {
    CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
    second.reset(packet);
  } while (kirino_packet_view(packet)->track.value != kirino_packet_view(first.get())->track.value);
  const auto &a = *kirino_packet_view(first.get()), &b = *kirino_packet_view(second.get());
  CHECK_EQ(a.track.value, b.track.value);
  CHECK_EQ(a.configuration_revision, b.configuration_revision);
  CHECK(!b.discontinuity);
  CHECK_EQ(b.epoch, a.epoch);
}

// The removal is still a configuration change for the recording origin
// (clock-binding design section 8): the estimate survives, degraded.
void removing_another_asset_loses_recording_continuity() {
  auto wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true);
  append(wire, av_mpt(video_anchor, audio_anchor, 8, 1));
  append(wire, media(1));
  append(wire, ntp(anchor_seconds << 32));
  append(wire, video_head());
  append(wire, signal(audio_mpt(audio_anchor, 60000, 9), 0x8000, 9));
  append(wire, filler(2048));
  append(wire, media(2, false));
  append(wire, filler());
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> first(packet,
                                                                        kirino_packet_release);
  KirinoClockPublication *published = nullptr;
  CHECK_EQ(kirino_demux_clock_publication(opened, &published), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> before(
      published, kirino_clock_publication_release);
  const auto origin = *kirino_clock_publication_recording_origin(published);
  CHECK(origin.estimated_utc.valid);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> second(nullptr,
                                                                         kirino_packet_release);
  do {
    CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
    second.reset(packet);
  } while (kirino_packet_view(packet)->track.value != kirino_packet_view(first.get())->track.value);
  CHECK_EQ(kirino_demux_clock_publication(opened, &published), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> after(
      published, kirino_clock_publication_release);
  const auto *degraded = kirino_clock_publication_recording_origin(published);
  CHECK_EQ(degraded->estimated_utc.value, origin.estimated_utc.value);
  CHECK_EQ(degraded->precision, KIRINO_RECORDING_PRECISION_DEGRADED);
}

// An audio layout change on the same asset (stereo to 5.1 component type) is a
// configuration change, not a loss: the continuing MPU is still delivered, on
// the same native epoch, under the new configuration revision.
void audio_layout_change_keeps_the_native_epoch() {
  auto wire = headers();
  append(wire, media(1));
  append(wire,
         signal(audio_mpt((anchor_seconds << 32) | 0x80000000, 60000, 9, 1, 0x0110, 9), 0x8000, 2));
  append(wire, filler(2048));
  append(wire, media(2, false));
  append(wire, filler());
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> first(packet,
                                                                        kirino_packet_release);
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> second(packet,
                                                                         kirino_packet_release);
  const auto &a = *kirino_packet_view(first.get()), &b = *kirino_packet_view(second.get());
  CHECK_EQ(a.track.value, b.track.value);
  CHECK(a.configuration_revision < b.configuration_revision);
  CHECK(b.pts.valid);
  CHECK_EQ(b.epoch, a.epoch);
}

void conflicted_first_component_cannot_complete_a_new_head() {
  auto wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true);
  append(wire, av_mpt(video_anchor, audio_anchor, 8, 1));
  append(wire, media());
  append(wire, filler(2048));
  auto changed = av_mpt(video_anchor, audio_anchor, 9, 1);
  size_t extended = 0;
  for (size_t i = 0; i + 2 < changed.size(); ++i)
    if (changed[i] == 0x80 && changed[i + 1] == 0x26)
      extended = i;
  CHECK(extended);
  changed[extended + 2 + changed[extended + 2]] = 1;
  append(wire, changed);
  append(wire, video_head());
  append(wire, filler());
  auto id = source_identity();
  Worker worker(wire, id.get());
  worker.next();
  CHECK(!worker.origin().media_origin.valid);
  worker.next();
  CHECK(!worker.origin().media_origin.valid);
  CHECK(!worker.origin().head_coverage);
}

void carried_initial_video_loss_must_predate_the_first_audio_sample() {
  for (bool before_audio : {true, false}) {
    auto wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true);
    append(wire, av_mpt(video_anchor, audio_anchor, 8, 1));
    const auto malformed = mmt_evidence_fixture::compressed(
        1, 0x61,
        mmt_fixture::mmtp_packet(
            0xf300, 1, 100U << 16, false,
            mmt_fixture::mpu_payload(1, {0}))); // A truncated pre-head video MFU.
    if (before_audio)
      append(wire, malformed);
    append(wire, media());
    if (!before_audio)
      append(wire, malformed);
    uint32_t sequence = 1;
    for (const Bytes &nal : {Bytes{0, 0, 0, 2, 0x46, 1}, Bytes{0, 0, 0, 3, 0x26, 1, 0xac},
                             Bytes{0, 0, 0, 2, 0x46, 1}}) {
      ++sequence;
      append(wire, mmt_evidence_fixture::compressed(
                       1, 0x61,
                       mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16, sequence == 2,
                                                mmt_fixture::mpu_payload(1, nal))));
    }
    append(wire, ntp(anchor_seconds << 32));
    append(wire, filler());
    auto id = source_identity();
    Worker worker(wire, id.get());
    worker.next();
    worker.next();
    CHECK_EQ(worker.origin().media_origin.valid, before_audio);
    CHECK_EQ(worker.origin().estimated_utc.valid, before_audio);
  }
}

void initial_video_continuation_after_audio_is_startup_recovery() {
  for (bool sequence_loss : {false, true}) {
    auto wire = signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true);
    append(wire, av_mpt(video_anchor, audio_anchor, 8, 1));
    append(wire, media());
    append(wire, mmt_evidence_fixture::compressed(
                     1, 0x61,
                     mmt_fixture::mmtp_packet(0xf300, 1, 100U << 16, false,
                                              mmt_fixture::mpu_payload(1, {0, 0, 0, 3, 2, 1, 0}))));
    uint32_t sequence = sequence_loss ? 2 : 1;
    for (const Bytes &nal : {Bytes{0, 0, 0, 2, 0x46, 1}, Bytes{0, 0, 0, 3, 0x26, 1, 0xac},
                             Bytes{0, 0, 0, 2, 0x46, 1}}) {
      ++sequence;
      append(wire, mmt_evidence_fixture::compressed(
                       1, 0x61,
                       mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16,
                                                sequence == (sequence_loss ? 3u : 2u),
                                                mmt_fixture::mpu_payload(1, nal))));
    }
    append(wire, ntp(anchor_seconds << 32));
    append(wire, filler());
    auto id = source_identity();
    Worker worker(wire, id.get());
    worker.next();
    worker.next();
    CHECK_EQ(worker.origin().media_origin.valid, !sequence_loss);
    CHECK_EQ(worker.origin().estimated_utc.valid, !sequence_loss);
  }
}

void absent_basic_does_not_hide_a_known_extended_array_overrun() {
  for (unsigned count : {4u, 5u}) {
    Harness h;
    auto wire = signal(declared_audio({1}, false, true), 0x8000, 1, true);
    for (unsigned i = 1; i <= count; ++i)
      append(wire, media(i, i == 1));
    h.feed(wire);
    std::cerr << "partial declaration count=" << count
              << " initial=" << h.parser->diagnostics().initial_tracks
              << " loss=" << h.parser->diagnostics().discontinuities << "\n";
    CHECK_EQ(h.parser->diagnostics().initial_tracks, 4u);
    CHECK_EQ(h.parser->diagnostics().discontinuities, count == 5 ? 1u : 0u);
  }
}

void initial_mapping_wait_after_audio_preserves_real_loss() {
  for (bool sequence_loss : {false, true}) {
    Bytes body{0xfc, 2, 0, 101, 0, 0, 2};
    for (unsigned track = 0; track < 2; ++track) {
      Bytes descriptors;
      mmt_fixture::descriptor(descriptors, 0x8011, {1, uint8_t(0x10 + track)});
      mmt_fixture::descriptor(descriptors, 0x8014,
                              {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
      mmt_fixture::timing_descriptors(descriptors, track + 1, 60000, 4,
                                      (anchor_seconds + track) << 32);
      mmt_fixture::asset(body, uint16_t(0xf310 + track), "mp4a", descriptors);
    }
    Bytes table{0x20, 8};
    mmt_fixture::append_u16(table, body.size());
    append(table, body);
    auto wire = signal(mmt_package_fixture::pa(table), 0x8000, 1, true);
    append(wire, media());
    append(wire, mmt_evidence_fixture::compressed(
                     1, 0x61,
                     mmt_fixture::mmtp_packet(0xf311, 1, 100U << 16, false,
                                              mmt_fixture::mpu_payload(1, {0x11, 0x22}))));
    append(wire, mmt_evidence_fixture::compressed(
                     1, 0x61,
                     mmt_fixture::mmtp_packet(0xf311, sequence_loss ? 3 : 2, 100U << 16, true,
                                              mmt_fixture::mpu_payload(2, {0x11, 0x22}))));
    append(wire, ntp(anchor_seconds << 32));
    append(wire, filler());
    auto id = source_identity();
    Worker worker(wire, id.get());
    worker.next();
    worker.next();
    CHECK_EQ(worker.origin().media_origin.valid, !sequence_loss);
    CHECK_EQ(worker.origin().estimated_utc.valid, !sequence_loss);
  }
}

SeekWire av_seek_wire(bool head_ntp = false) {
  SeekWire w;
  append(w.head, signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 1, true));
  append(w.head, av_mpt(video_anchor, audio_anchor, 8, 1));
  if (head_ntp)
    append(w.head, ntp(anchor_seconds << 32));
  // The later audio head comes first in source order.
  append(w.head, media(1));
  append(w.head, video_head());
  append(w.head, filler());
  // After the seek, audio alone gives the candidate.
  append(w.later, signal(mmt_package_fixture::package_list(1, {{101, 0x8000}}), 0, 2, true));
  append(w.later,
         av_mpt(video_anchor + (UINT64_C(5) << 32), audio_anchor + (UINT64_C(5) << 32), 9, 2));
  append(w.later, ntp((anchor_seconds + 4) << 32));
  append(w.later, media(2, true, 2));
  append(w.later, media(3, false, 2));
  append(w.later, filler(8192));
  return w;
}

// The seek worker reads only the audio head, which is not the earliest
// component, before it seeks: an incomplete head neither conflicts with nor
// replaces the seeded origin.
void seeded_worker_partial_head_does_not_conflict() {
  KirinoRecordingOriginView contiguous{};
  {
    auto id = source_identity();
    Worker c(joined(av_seek_wire(true)), id.get());
    c.next();
    CHECK(!c.origin().head_coverage);
    c.next();
    contiguous = c.origin();
    CHECK_EQ(contiguous.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  }
  auto id = source_identity();
  const auto w = av_seek_wire();
  Origin seed{nullptr, kirino_recording_origin_release};
  {
    Worker first(w.head, id.get());
    first.next();
    first.next();
    seed = first.publication();
  }
  const auto seeded = *kirino_recording_origin_view(seed.get());
  CHECK(seeded.head_coverage);
  CHECK(seeded.media_origin.valid);
  CHECK(!seeded.estimated_utc.valid);
  CHECK_EQ(seeded.media_origin.value, contiguous.media_origin.value);
  Worker second(joined(w), id.get(), true, seed.get());
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(second.demux.get(), &packet), KIRINO_OK);
  CHECK_EQ(kirino_packet_view(packet)->codec, KIRINO_CODEC_AAC_LATM);
  kirino_packet_release(packet);
  const auto partial = second.origin();
  CHECK(partial.reason != KIRINO_RECORDING_REASON_CONFLICT);
  CHECK(!partial.estimated_utc.valid);
  CHECK(partial.media_origin.valid);
  CHECK_EQ(partial.media_origin.value, seeded.media_origin.value);
  second.seek(w.head.size());
  second.next();
  second.next();
  const auto v = second.origin();
  CHECK(v.reason != KIRINO_RECORDING_REASON_CONFLICT);
  CHECK_EQ(v.media_origin.value, seeded.media_origin.value);
  check_matches(v, contiguous);
}

void only_first_projectable_sample_per_epoch() {
  check_matches(seek_after_seed(Later::unknown_first, true, false, 3), contiguous_head_estimate());
}

// A contradicting clock journal is reported on the pending head, as before the
// analysis took over the head estimate.
void ambiguous_head_projection_reports_conflict() {
  auto wire = headers();
  append(wire, ntp((anchor_seconds << 32) | 0x80000000));
  append(wire, ntp((anchor_seconds << 32) | 0x7fffffff));
  append(wire, media());
  input_test::pad_tlv(wire);
  fixture::MemorySource memory(wire);
  auto source = memory.source();
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &opened), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(opened, &packet), KIRINO_OK);
  kirino_packet_release(packet);
  KirinoClockPublication *raw = nullptr;
  CHECK_EQ(kirino_demux_clock_publication(opened, &raw), KIRINO_OK);
  const auto o = *kirino_clock_publication_recording_origin(raw);
  kirino_clock_publication_release(raw);
  CHECK(o.head_coverage);
  CHECK(!o.estimated_utc.valid);
  CHECK_EQ(o.state, KIRINO_RECORDING_ORIGIN_PENDING);
  CHECK_EQ(o.reason, KIRINO_RECORDING_REASON_CONFLICT);
}

void mmt_seek_without_policy_has_no_estimate() {
  const auto v = seek_after_seed(Later::plain, false, false);
  CHECK(!v.estimated_utc.valid);
  CHECK(v.media_origin.valid);
}

void mmt_discontinuity_drops_the_candidate() {
  const auto v = seek_after_seed(Later::discontinuity, true, false, 3);
  CHECK(!v.estimated_utc.valid);
  CHECK(v.media_origin.valid);
}

// As with TS, a first feed after the head loses the head without an explicit epoch.
void mmt_first_feed_after_head_loses_head() {
  Harness h;
  h.offset = 188;
  h.feed(headers());
  KirinoRecordingOriginView v{};
  CHECK_EQ(kirino_analysis_query_recording_origin(h.raw.get(), &v), KIRINO_OK);
  CHECK_EQ(v.reason, KIRINO_RECORDING_REASON_HEAD_MISSING);
  CHECK_EQ(v.state, KIRINO_RECORDING_ORIGIN_UNAVAILABLE);
}

void received_program_chronology_survives_one_feed() {
  Harness h;
  auto wire = headers();
  append(wire, ntp((anchor_seconds - 2) << 32));
  append(wire, pf(3, 0x1234));
  append(wire, ntp((anchor_seconds - 1) << 32));
  append(wire, media());
  append(wire, ntp((anchor_seconds + 1) << 32));
  append(wire, pf(4, 0x4321));
  append(wire, ntp((anchor_seconds + 2) << 32));
  h.feed(wire);
  auto sample = h.next();
  auto e = h.bind(*sample);
  CHECK(e);
  auto c = h.clock();
  CHECK_EQ(c->mmt_history->programs.size(), 2u);
  CHECK_EQ(c->mmt_history->ntp.size(), 4u);
  auto p = h.project(e);
  CHECK_EQ(p->view.state, KIRINO_PROJECTION_KNOWN);
  CHECK(p->view.present);
  CHECK_EQ(p->view.present->event_id, 0x1234u);
  CHECK_EQ(p->view.program_source.kind, KIRINO_TRANSPORT_MMT);
  CHECK_EQ(p->view.lower_utc_witness.value.mmt.era, 0);
  CHECK(p->view.lower_utc_witness.value.mmt.has_era);
  CHECK_EQ(p->view.utc_lower.value, INT64_C(750483902499999));
  auto stamp = timing::evidence_stamp(e);
  ++stamp.presentation_epoch;
  CHECK_EQ(h.project(e, stamp)->view.reason, KIRINO_PROJECTION_FOREIGN_SCOPE);
  stamp = timing::evidence_stamp(e);
  ++stamp.native_epoch;
  CHECK_EQ(h.project(e, stamp)->view.reason, KIRINO_PROJECTION_FOREIGN_SCOPE);
  stamp = timing::evidence_stamp(e);
  stamp.evidence = nullptr;
  CHECK_EQ(h.project(e, stamp)->view.reason, KIRINO_PROJECTION_NO_EVIDENCE);
  h.parser.reset();
  h.raw.reset();
  h.identity.reset();
  c.reset();
  sample.reset();
  e.reset();
  CHECK_EQ(std::string_view(reinterpret_cast<const char *>(p->view.present->details.mmt.title.raw),
                            p->view.present->details.mmt.title.raw_size),
           "録画された番組");
  CHECK_EQ(p->view.present->event_id, 0x1234u);
}

void utc_profile_unknown_and_conflict_controls() {
  for (unsigned control = 0; control < 6; ++control) {
    Harness h;
    auto wire = headers();
    if (control != 0)
      append(wire, ntp((anchor_seconds - 2) << 32,
                       control == 1   ? 0xe5
                       : control == 2 ? 0x24
                                      : 0x25,
                       1, control != 3));
    append(wire, pf(3, 0x1234));
    if (control != 0)
      append(wire, ntp((anchor_seconds - 1) << 32, 0x25));
    if (control == 4)
      append(wire, ntp(anchor_seconds << 32, 0x25, 2));
    if (control == 5) {
      auto calendar = mmt_fixture::mh_tot_message();
      mmt_information_fixture::seal(calendar);
      append(wire, signal(calendar, 0xff03, 1));
      append(wire, ntp(anchor_seconds << 32));
    }
    append(wire, media());
    h.feed(wire);
    auto sample = h.next();
    auto e = h.bind(*sample);
    CHECK(e);
    auto p = h.project(e);
    CHECK(p->view.state != KIRINO_PROJECTION_KNOWN);
  }
  Harness era;
  auto wire = headers(UINT64_C(100) << 32);
  append(wire, ntp(UINT64_C(99) << 32));
  append(wire, media());
  era.feed(wire);
  auto sample = era.next();
  auto e = era.bind(*sample);
  CHECK(e);
  auto c = era.clock();
  const auto p = timing::project_mmt_clock(*e, *c->mmt_history, e->begin_us);
  CHECK_EQ(p.state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(p.utc_lower.value, INT64_C(2085978595999999));
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc > 1) {
      const std::string_view selected = argv[1];
      if (selected == "dvr-bridge-prefix")
        dvr_live_origin_bridge_preserves_known_head(1189);
      else if (selected == "dvr-bridge")
        dvr_live_origin_bridge_preserves_known_head();
      else if (selected == "preflow")
        preflow_authority_switch_retires_pending_declarations();
      else if (selected == "exhaustion")
        absent_basic_does_not_hide_a_known_extended_array_overrun();
      else if (selected == "configuration")
        independent_configuration_semantics_reject_raw_ahead_changes();
      else if (selected == "region")
        presentation_region_changes_are_configuration_changes();
      else if (selected == "pressure")
        derived_clocks_do_not_pin_mandatory_configuration_slots();
      else if (selected == "ambiguity")
        ambiguous_programs_affect_only_eligible_targets();
      else if (selected == "removal")
        removing_another_asset_keeps_the_native_epoch();
      else if (selected == "removal-origin")
        removing_another_asset_loses_recording_continuity();
      else if (selected == "layout")
        audio_layout_change_keeps_the_native_epoch();
      else
        CHECK(false);
      return 0;
    }
    dvr_live_origin_bridge_preserves_known_head();
    dvr_live_origin_bridge_preserves_known_head(1189);
    origin_seed_waits_for_the_selected_service();
    repeated_native_seeks_preserve_the_origin_and_asymmetric_anchor();
    head_seed_roundtrip_preserves_both_anchor_bounds_and_transport_owner();
    equivalent_receipts_bind_without_observing_the_used_receipt();
    split_receipts_and_repeated_overlapping_declarations();
    complete_array_conflict_is_sticky_and_bounded();
    absent_basic_does_not_hide_a_known_extended_array_overrun();
    preflow_authority_switch_retires_pending_declarations();
    flow_before_and_after_declaration_are_scoped();
    independent_configuration_semantics_reject_raw_ahead_changes();
    presentation_region_changes_are_configuration_changes();
    derived_clocks_do_not_pin_mandatory_configuration_slots();
    ambiguous_programs_affect_only_eligible_targets();
    actual_5994_reordered_access_units_keep_native_generation();
    declared_minimum_head_preserves_real_sample_stamp();
    head_metadata_limit_preserves_media_delivery();
    submicrosecond_heads_choose_the_exact_earliest_component();
    loss_after_the_first_sample_rejects_late_head_utc();
    conflicted_first_component_cannot_complete_a_new_head();
    removing_another_asset_keeps_the_native_epoch();
    removing_another_asset_loses_recording_continuity();
    audio_layout_change_keeps_the_native_epoch();
    carried_initial_video_loss_must_predate_the_first_audio_sample();
    initial_video_continuation_after_audio_is_startup_recovery();
    initial_mapping_wait_after_audio_preserves_real_loss();
    actual_era_rollover_fraction_and_latest_unknown_clock();
    signed_precision_bounds_and_activation_are_not_exact_time();
    signalling_completion_brackets_are_after_interleaved_ntp();
    complete_empty_partial_and_evicted_programs_remain_distinct();
    std::cerr << "binding ownership\n";
    actual_binding_and_owner_budget();
    std::cerr << "head qualification\n";
    head_loss_duplicate_and_real_reacquisition();
    std::cerr << "run churn\n";
    frequent_head_loss_outlives_the_closed_run_inventory();
    std::cerr << "authority\n";
    current_roster_and_no_plt_authority();
    optional_clock_refusal_recovers_without_pinning_catalog_history();
    origin_requires_the_actual_initial_component_head();
    loss_without_a_new_bound_stamp_preserves_only_estimate();
    std::cerr << "chronology\n";
    received_program_chronology_survives_one_feed();
    std::cerr << "UTC controls\n";
    utc_profile_unknown_and_conflict_controls();
    std::cerr << "recording origin\n";
    bool failed = false;
    for (const auto &[name, test] : std::initializer_list<std::pair<const char *, void (*)()>>{
             {"head_ntp_after_head_sample_resolves", head_ntp_after_head_sample_resolves},
             {"seeded_seek_matches_contiguous_head_estimate",
              seeded_seek_matches_contiguous_head_estimate},
             {"seeded_worker_complete_one_track_head_does_not_conflict",
              seeded_worker_complete_one_track_head_does_not_conflict},
             {"seeded_worker_partial_head_does_not_conflict",
              seeded_worker_partial_head_does_not_conflict},
             {"ambiguous_head_projection_reports_conflict",
              ambiguous_head_projection_reports_conflict},
             {"only_first_projectable_sample_per_epoch", only_first_projectable_sample_per_epoch},
             {"mmt_seek_without_policy_has_no_estimate", mmt_seek_without_policy_has_no_estimate},
             {"mmt_discontinuity_drops_the_candidate", mmt_discontinuity_drops_the_candidate},
             {"mmt_first_feed_after_head_loses_head", mmt_first_feed_after_head_loses_head}}) {
      try {
        test();
      } catch (const std::exception &e) {
        std::cerr << name << " FAILED: " << e.what() << '\n';
        failed = true;
      }
    }
    if (failed)
      return 1;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
