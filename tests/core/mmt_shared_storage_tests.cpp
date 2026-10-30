// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "check.hpp"
#include "input/input_internal.hpp"
#include "mmt/parser.hpp"
#include "mmt_fixture.hpp"
#include <algorithm>
#include <iostream>
#include <memory>

using namespace kirino::mmt;

static std::vector<uint8_t> media_wire() {
  auto wire = mmt_fixture::discovery_stream();
  mmt_fixture::append_video_access_unit(wire, 1);
  for (uint32_t sequence : {1, 2}) {
    const auto packet = mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(
               0xf310, sequence, 100U << 16U, true,
               mmt_fixture::mpu_payload(1, sequence == 1 ? std::vector<uint8_t>{0x11, 0x22}
                                                         : std::vector<uint8_t>{0x33, 0x44})));
    wire.insert(wire.end(), packet.begin(), packet.end());
  }
  return wire;
}

static void two_ordinary_parsers_share_actual_budget_and_keep_independent_state() {
  KirinoSourceIdentity *raw = nullptr;
  CHECK_EQ(kirino_source_identity_create(&raw), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      raw, kirino_source_identity_release);
  KirinoObservationID first{}, second{}, third{};
  CHECK_EQ(kirino::next_acquisition(*raw, first), KIRINO_OK);
  CHECK_EQ(kirino::next_acquisition(*raw, second), KIRINO_OK);
  CHECK_EQ(kirino::next_acquisition(*raw, third), KIRINO_OK);
  CHECK_EQ(first.source.value, second.source.value);
  CHECK(first.acquisition_epoch != second.acquisition_epoch);
  Budget budget;
  {
    Parser primary(first, raw->catalog, first.acquisition_epoch, budget);
    const auto constructor_bytes = budget.usage(StorageKind::parser).bytes;
    std::unique_ptr<Parser> peer;
    KirinoStatus status = KIRINO_OK;
    try {
      peer = std::make_unique<Parser>(second, raw->catalog, second.acquisition_epoch, budget);
    } catch (const kirino::api::Error &error) {
      status = error.status;
    }
    std::cout << "first=1 second=" << bool(peer) << " secondStatus=" << status
              << " parserBefore=" << constructor_bytes
              << " parserAfter=" << budget.usage(StorageKind::parser).bytes << '\n';
    CHECK_EQ(status, KIRINO_OK);
    CHECK(peer);
    CHECK_EQ(primary.identity_registry(), peer->identity_registry());
    const auto wire = media_wire();
    CHECK_EQ(primary.feed(wire, 0), KIRINO_OK);
    const auto information = primary.information();
    CHECK(information);
    const auto epoch = primary.native_epoch();
    const auto diagnostics = primary.diagnostics();
    const auto selection = primary.selection_info();
    const auto stable = [&] {
      CHECK(primary.information() == information);
      CHECK_EQ(primary.native_epoch(), epoch);
      CHECK_EQ(primary.diagnostics().malformed, diagnostics.malformed);
      CHECK_EQ(primary.diagnostics().discontinuities, diagnostics.discontinuities);
      CHECK_EQ(primary.diagnostics().resource_limits, diagnostics.resource_limits);
      CHECK_EQ(primary.selection_info().acquisition.state, selection.acquisition.state);
      CHECK_EQ(primary.selection_info().acquisition.reasons, selection.acquisition.reasons);
      CHECK_EQ(primary.selection_info().observation.acquisition_epoch, first.acquisition_epoch);
      CHECK_EQ(primary.selection_info().selected_service.value, selection.selected_service.value);
    };
    for (size_t i = 0; i < wire.size(); ++i)
      CHECK_EQ(peer->feed(std::span(wire).subspan(i, 1), i), KIRINO_OK);
    CHECK_EQ(peer->finish(), KIRINO_OK);
    stable();
    CHECK(peer->information() != information);
    std::vector<std::shared_ptr<const Sample>> expected;
    std::shared_ptr<const Sample> sample;
    while (peer->next(sample) == KIRINO_OK)
      expected.push_back(std::move(sample));
    CHECK_EQ(expected.size(), 3u);
    CHECK_EQ(peer->reset(third), KIRINO_OK);
    CHECK_EQ(peer->feed(mmt_fixture::discovery_stream(), 0), KIRINO_OK);
    stable();
    peer->cancel();
    CHECK_EQ(peer->next(sample), KIRINO_CANCELLED);
    stable();
    peer.reset();
    stable();
    CHECK_EQ(primary.finish(), KIRINO_OK);
    size_t index = 0;
    while (primary.next(sample) == KIRINO_OK) {
      CHECK(index < expected.size());
      const auto &other = *expected[index++];
      CHECK(sample->payload == other.payload);
      CHECK_EQ(sample->header.track.value, other.header.track.value);
      CHECK_EQ(sample->header.observation.acquisition_epoch, first.acquisition_epoch);
      CHECK_EQ(other.header.observation.acquisition_epoch, second.acquisition_epoch);
      CHECK_EQ(sample->header.pts.value, other.header.pts.value);
      CHECK_EQ(sample->header.pts.timescale, other.header.pts.timescale);
      CHECK_EQ(sample->header.dts.value, other.header.dts.value);
      CHECK_EQ(sample->header.epoch, other.header.epoch);
      CHECK(sample->header.source_timing);
      CHECK(other.header.source_timing);
      const auto &a = *sample->header.source_timing, &b = *other.header.source_timing;
      CHECK_EQ(a.ntp, 100ULL << 32U);
      CHECK_EQ(a.ntp, b.ntp);
      CHECK_EQ(a.pts_offset, b.pts_offset);
      CHECK_EQ(a.dts_offset, b.dts_offset);
      CHECK_EQ(a.timescale, b.timescale);
      CHECK_EQ(a.access_unit_index, b.access_unit_index);
      CHECK(a.timestamp_receipt == b.timestamp_receipt);
      CHECK(a.extended_timestamp_receipt == b.extended_timestamp_receipt);
    }
    CHECK_EQ(index, expected.size());
    CHECK_EQ(primary.next(sample), KIRINO_END);
    std::cout << "samples=" << index << " parser=" << budget.usage(StorageKind::parser).bytes
              << " parent=" << budget.usage().bytes << '\n';
  }
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
}

int main() {
  try {
    two_ordinary_parsers_share_actual_budget_and_keep_independent_state();
    std::cout << "PASS ordinary independent parser storage and wire state\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
