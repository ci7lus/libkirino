// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "demux/mmt_demux.hpp"
#include "input/input_internal.hpp"
#include "kirino/demux.h"
#include "mmt/parser.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "timing/mmt_clock_journal.hpp"
#include <iostream>
#include <set>

namespace mmt_clock_fixture {
using namespace kirino;
using Bytes = std::vector<uint8_t>;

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
} // namespace mmt_clock_fixture
