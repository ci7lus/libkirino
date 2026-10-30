// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/parser.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include <algorithm>
#include <iostream>

namespace {
using namespace kirino::mmt;
using namespace mmt_package_fixture;

struct Feed {
  Budget budget;
  std::shared_ptr<kirino::catalog::Identities> ids =
      std::make_shared<kirino::catalog::Identities>(KirinoSourceID{418});
  Parser parser;
  uint64_t offset = 0;
  uint32_t sequence = 1;

  explicit Feed(Collection mode = Collection::information)
      : parser({{418}, 1}, ids, 1, budget, mode) {}

  void raw(Bytes bytes) {
    const auto end = mmt_fixture::tlv(0xff, {0xff, 0xff});
    bytes.insert(bytes.end(), end.begin(), end.end());
    CHECK_EQ(parser.feed(bytes, offset), KIRINO_OK);
    offset += bytes.size();
  }

  KirinoStatus send(const Bytes &message, uint16_t packet, uint16_t context, uint8_t address) {
    auto bytes = mmt_evidence_fixture::compressed(
        context, 0x60, mmt_fixture::signalling_mmtp(sequence++, 0, message, packet), address);
    const auto end = mmt_fixture::tlv(0xff, {0xff, 0xff});
    bytes.insert(bytes.end(), end.begin(), end.end());
    const auto status = parser.feed(bytes, offset);
    offset += bytes.size();
    return status;
  }
};

void changed_route_revokes_current_proof_without_retiring_identity() {
  Feed input;
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  CHECK_EQ(input.send(video_mpt(102), 0x8001, 2, 2), KIRINO_OK);
  const auto original = input.parser.information();
  const auto track = original->inventory->tracks[0];
  const auto other = original->inventory->tracks[1];
  const auto service = track->data.description.service;
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
  CHECK_EQ(input.send({}, 0, 1, 3), KIRINO_OK);
  const auto rebound = input.parser.information();
  CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
  CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
  CHECK_EQ(rebound->inventory->tracks.size(), 1u);
  CHECK(rebound->inventory->tracks[0] == other);
  CHECK(!rebound->inventory->services[0].mpt_acquired);
  CHECK(rebound->inventory->services[1].mpt_acquired);
  CHECK(rebound->typed_revision > original->typed_revision);
  CHECK_EQ(original->inventory->tracks.size(), 2u);
  CHECK(original->inventory->services[0].mpt_acquired);
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 3), KIRINO_OK);
  const auto reacquired = input.parser.information();
  const auto found = std::find_if(
      reacquired->inventory->tracks.begin(), reacquired->inventory->tracks.end(),
      [&](const auto &candidate) { return candidate->data.transport == track->data.transport; });
  CHECK(found != reacquired->inventory->tracks.end());
  CHECK_EQ((*found)->data.description.track.value, track->data.description.track.value);
  CHECK_EQ((*found)->data.description.service.value, service.value);
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
}

void identical_route_is_idempotent_under_pressure_and_failed_rebind_fences_registry() {
  Feed input;
  CHECK_EQ(input.send(video_mpt(101), 0x8000, 1, 1), KIRINO_OK);
  const auto original = input.parser.information();
  const auto track = original->inventory->tracks[0];
  auto blocker = input.budget.reserve(StorageKind::catalog,
                                      input.budget.available_bytes(StorageKind::catalog));
  CHECK_EQ(input.send({}, 0, 1, 1), KIRINO_OK);
  CHECK(input.parser.information() == original);
  CHECK(input.ids->mmt_track(1, track->data.transport).id.value);
  CHECK_EQ(input.send({}, 0, 1, 2), KIRINO_LIMIT);
  CHECK_EQ(input.ids->mmt_track(1, track->data.transport).id.value, 0u);
  CHECK_EQ(input.ids->mmt_service(1, track->data.transport.service).value, 0u);
  CHECK_EQ(original->flows[0]->generation, 1u);
  CHECK_EQ(original->inventory->tracks.size(), 1u);
}

Bytes media() {
  Bytes bytes;
  mmt_fixture::append_video_access_unit(bytes, 1);
  for (uint32_t sequence = 1; sequence <= 2; ++sequence) {
    const auto packet = mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(0xf310, sequence, 100U << 16U, true,
                                    mmt_fixture::mpu_payload(1, {0x11, 0x22})));
    bytes.insert(bytes.end(), packet.begin(), packet.end());
  }
  return bytes;
}

void rebind_discards_pending_media_but_first_and_equal_headers_preserve_it() {
  for (const bool known : {false, true}) {
    Feed input(Collection::playback);
    if (known)
      CHECK_EQ(input.send(mmt_fixture::discovery_message(), 0, 1, 1), KIRINO_OK);
    else
      input.raw(mmt_fixture::discovery_stream());
    input.raw(media());
    std::shared_ptr<const Sample> retained;
    CHECK_EQ(input.parser.next(retained), KIRINO_OK);
    CHECK(retained && !retained->payload.empty());
    CHECK_EQ(input.send({}, 0, 1, 1), KIRINO_OK);
    std::shared_ptr<const Sample> next;
    CHECK_EQ(input.parser.next(next), KIRINO_OK);
    CHECK_EQ(input.send({}, 0, 1, 2), KIRINO_OK);
    CHECK_EQ(input.parser.next(next), KIRINO_AGAIN);
    CHECK(!next);
    CHECK(!retained->payload.empty());
    CHECK_EQ(input.send(mmt_fixture::discovery_message(), 0, 1, 2), KIRINO_OK);
    input.raw(media());
    CHECK_EQ(input.parser.next(next), KIRINO_OK);
    CHECK_EQ(next->header.track.value, retained->header.track.value);
  }
}
} // namespace

int main() {
  try {
    changed_route_revokes_current_proof_without_retiring_identity();
    identical_route_is_idempotent_under_pressure_and_failed_rebind_fences_registry();
    rebind_discards_pending_media_but_first_and_equal_headers_preserve_it();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
