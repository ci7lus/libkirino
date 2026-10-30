// SPDX-License-Identifier: MPL-2.0
#include "../../support/check.hpp"
#include "../../support/mmt_package_fixture.hpp"
#include <aribtlv/demuxer.hpp>
#include <fstream>
#include <memory_resource>
#include <optional>
#include <string_view>

namespace {
struct Sink final : aribtlv::Sink {
  size_t snapshots = 0, units = 0, resource_errors = 0;
  std::optional<uint16_t> tag;
  std::vector<aribtlv::FlowBinding> bindings;
  std::vector<aribtlv::NtpObservation> ntp;
  aribtlv::storage::Vector<aribtlv::AssetTiming> timing;

  void onService(const aribtlv::ServiceInfo &) override {}

  void onTrack(const aribtlv::TrackInfo &value) override { tag = value.component_tag; }

  void onAccessUnit(aribtlv::AccessUnit &&) override { ++units; }

  void onError(const aribtlv::Error &error) override {
    resource_errors += error.code == aribtlv::ErrorCode::ResourceLimit;
  }

  void onFlowBinding(const aribtlv::FlowBinding &value) override { bindings.push_back(value); }

  void onNtpObservation(const aribtlv::NtpObservation &value) override { ntp.push_back(value); }

  void onMptSnapshot(const aribtlv::MptSnapshot &value) override {
    ++snapshots;
    CHECK_EQ(value.tracks.size(), 1u);
    tag = value.tracks[0].component_tag;
    timing = value.asset_timing;
  }
};

void tag_presence() {
  for (auto policy : {aribtlv::CollectionPolicy::Information, aribtlv::CollectionPolicy::Playback,
                      aribtlv::CollectionPolicy::Full})
    for (const int declared : {-1, 0, 0x1230}) {
      std::vector<uint8_t> descriptors;
      if (declared >= 0) {
        mmt_fixture::descriptor(descriptors, 0x8011, {uint8_t(declared >> 8), uint8_t(declared)});
        mmt_fixture::descriptor(descriptors, 0x8010, {0, 0, 0x45, 0x67, 0, 'e', 'n', 'g'});
      }
      std::vector<uint8_t> body{0xfc, 2, 0, 101, 0, 0, 1};
      mmt_fixture::asset(body, 0xf300, "hev1", descriptors);
      std::vector<uint8_t> table{0x20, 1};
      mmt_fixture::append_u16(table, body.size());
      table.insert(table.end(), body.begin(), body.end());
      auto bytes = mmt_package_fixture::wire(1, mmt_package_fixture::pa(table), 0x8000);
      Sink sink;
      aribtlv::Limits limits;
      limits.collection_policy = policy;
      limits.collect_application_resources = false;
      aribtlv::Demuxer parser(sink, limits);
      parser.push(bytes.data(), bytes.size());
      CHECK_EQ(sink.snapshots, 1u);
      CHECK_EQ(sink.tag.has_value(), declared >= 0);
      if (declared >= 0)
        CHECK_EQ(*sink.tag, uint16_t(declared));
      CHECK_EQ(sink.units, 0u);
    }
}

std::vector<uint8_t> compressed(uint16_t cid, uint8_t mode, const std::vector<uint8_t> &payload,
                                uint8_t address = 1) {
  std::vector<uint8_t> bytes{uint8_t(cid >> 4), uint8_t(cid << 4), mode};
  if (mode == 0x20) {
    std::vector<uint8_t> header(20);
    header[0] = 0x45;
    header[7] = 17;
    header[8] = address;
    header[12] = 239;
    header[16] = 0x12;
    header[17] = 0x34;
    header[18] = 0x56;
    header[19] = 0x78;
    bytes.insert(bytes.end(), header.begin(), header.end());
  } else if (mode == 0x60) {
    std::vector<uint8_t> header(42);
    header[0] = 0x60;
    header[4] = 17;
    header[6] = address;
    header[22] = 0xff;
    header[38] = 0x12;
    header[39] = 0x34;
    header[40] = 0x56;
    header[41] = 0x78;
    bytes.insert(bytes.end(), header.begin(), header.end());
  } else if (mode == 0x21)
    bytes.insert(bytes.end(), {0, 1});
  bytes.insert(bytes.end(), payload.begin(), payload.end());
  return mmt_fixture::tlv(3, bytes);
}

void finish_packet(aribtlv::Demuxer &parser, const std::vector<uint8_t> &bytes) {
  parser.push(bytes.data(), bytes.size());
  const auto boundary = mmt_fixture::tlv(0xff, {0xff, 0xff});
  parser.push(boundary.data(), boundary.size());
}

void full_headers_expose_actual_routes() {
  for (auto mode : {0x20, 0x60}) {
    Sink sink;
    aribtlv::Limits limits;
    limits.collection_policy = aribtlv::CollectionPolicy::Information;
    aribtlv::Demuxer parser(sink, limits);
    const auto message = mmt_package_fixture::video_mpt(101);
    auto bytes =
        compressed(0x123, uint8_t(mode), mmt_fixture::signalling_mmtp(1, 0, message, 0x8000));
    finish_packet(parser, bytes);
    CHECK_EQ(sink.bindings.size(), 1u);
    CHECK_EQ(sink.bindings[0].context_id, 0x123u);
    CHECK_EQ(sink.bindings[0].flow.ip_version, mode == 0x20 ? 4u : 6u);
    CHECK_EQ(sink.bindings[0].flow.source[0], 1u);
    CHECK_EQ(sink.bindings[0].flow.source_port, 0x1234u);
    CHECK_EQ(sink.bindings[0].flow.destination_port, 0x5678u);
    CHECK_EQ(sink.bindings[0].input_offset, 0u);
    CHECK_EQ(sink.snapshots, 1u);
    bytes =
        compressed(0x123, uint8_t(mode + 1), mmt_fixture::signalling_mmtp(2, 0, message, 0x8000));
    finish_packet(parser, bytes);
    CHECK_EQ(sink.bindings.size(), 1u);
    CHECK_EQ(sink.snapshots, 2u);
    CHECK_EQ(sink.units, 0u);
  }
}

void information_timing_precedes_media() {
  Sink sink;
  aribtlv::Limits limits;
  limits.collection_policy = aribtlv::CollectionPolicy::Information;
  aribtlv::Demuxer parser(sink, limits);
  finish_packet(parser, mmt_package_fixture::wire(1, mmt_package_fixture::video_mpt(101), 0x8000));
  CHECK_EQ(sink.timing.size(), 1u);
  CHECK_EQ(sink.timing[0].packet_id, 0xf300u);
  CHECK_EQ(sink.timing[0].declared_timescale, std::optional<uint32_t>(180000));
  CHECK_EQ(sink.timing[0].timestamps.size(), 1u);
  CHECK_EQ(sink.timing[0].timestamps[0].sequence, 1u);
  CHECK_EQ(sink.timing[0].timestamps[0].ntp, 100ULL << 32);
  CHECK_EQ(sink.timing[0].extended_timestamps.size(), 1u);
  CHECK_EQ(sink.timing[0].extended_timestamps[0].dts_pts_offsets.size(), 1u);
  CHECK_EQ(sink.timing[0].extended_timestamps[0].pts_offsets[0], 3000u);
  CHECK_EQ(sink.units, 0u);
}

void route_replacement_fences_fragment_assembly() {
  for (const bool unknown_start : {false, true})
    for (const bool changed : {false, true}) {
      Sink sink;
      aribtlv::Limits limits;
      limits.collection_policy = aribtlv::CollectionPolicy::Information;
      aribtlv::Demuxer parser(sink, limits);
      const auto message = mmt_package_fixture::video_mpt(101);
      const auto split = message.size() / 2;
      auto bytes = compressed(1, unknown_start ? 0x61 : 0x60,
                              mmt_fixture::signalling_mmtp(
                                  1, 0x40, {message.begin(), message.begin() + split}, 0x8000));
      finish_packet(parser, bytes);
      CHECK_EQ(sink.snapshots, 0u);
      bytes = compressed(
          1, 0x60,
          mmt_fixture::signalling_mmtp(2, 0xc0, {message.begin() + split, message.end()}, 0x8000),
          changed ? 2 : 1);
      finish_packet(parser, bytes);
      CHECK_EQ(sink.snapshots, unknown_start || !changed ? 1u : 0u);
      bytes = compressed(1, 0x61, mmt_fixture::signalling_mmtp(3, 0, message, 0x8000));
      finish_packet(parser, bytes);
      CHECK_EQ(sink.snapshots, unknown_start || !changed ? 2u : 1u);
    }
}

void binding_capacity_and_reset_are_bounded() {
  Sink sink;
  aribtlv::Limits limits;
  limits.collection_policy = aribtlv::CollectionPolicy::Information;
  limits.max_contexts = 1;
  aribtlv::Demuxer parser(sink, limits);
  const auto message = mmt_package_fixture::video_mpt(101);
  finish_packet(parser, compressed(1, 0x60, mmt_fixture::signalling_mmtp(1, 0, message, 0x8000)));
  finish_packet(parser, compressed(2, 0x60, mmt_fixture::signalling_mmtp(1, 0, message, 0x8000)));
  CHECK_EQ(sink.bindings.size(), 1u);
  CHECK_EQ(sink.snapshots, 1u);
  CHECK_GT(sink.resource_errors, 0u);
  parser.reset();
  finish_packet(parser, compressed(2, 0x60, mmt_fixture::signalling_mmtp(1, 0, message, 0x8000)));
  CHECK_EQ(sink.bindings.size(), 2u);
  CHECK_EQ(sink.snapshots, 2u);
}

void route_and_payload_share_context_capacity() {
  Sink sink;
  aribtlv::Limits limits;
  limits.collection_policy = aribtlv::CollectionPolicy::Information;
  limits.max_contexts = 1;
  aribtlv::Demuxer parser(sink, limits);
  std::vector<uint8_t> ntp(48);
  ntp[0] = 0x24;
  auto bytes = compressed(1, 0x60, ntp);
  bytes[47] = 0;
  bytes[48] = 123;
  finish_packet(parser, bytes);
  CHECK_EQ(sink.ntp.size(), 1u);
  const auto message = mmt_package_fixture::video_mpt(101);
  finish_packet(parser, compressed(2, 0x61, mmt_fixture::signalling_mmtp(1, 0, message, 0x8000)));
  CHECK_EQ(sink.snapshots, 0u);
  CHECK_GT(sink.resource_errors, 0u);
}

void retained_timing_owns_nested_resource() {
  std::weak_ptr<std::pmr::memory_resource> lifetime;
  {
    Sink sink;
    auto resource = std::make_shared<std::pmr::unsynchronized_pool_resource>();
    lifetime = resource;
    {
      aribtlv::Limits limits;
      limits.collection_policy = aribtlv::CollectionPolicy::Information;
      aribtlv::Demuxer parser(sink, limits, resource);
      auto bytes = mmt_package_fixture::wire(1, mmt_package_fixture::video_mpt(101), 0x8000);
      finish_packet(parser, bytes);
      std::fill(bytes.begin(), bytes.end(), 0);
    }
    resource.reset();
    CHECK(!lifetime.expired());
    CHECK_EQ(sink.timing[0].timestamps[0].ntp, 100ULL << 32);
    CHECK_EQ(sink.timing[0].extended_timestamps[0].pts_offsets[0], 3000u);
  }
  CHECK(lifetime.expired());
}

void ntp_has_raw_provenance_without_media() {
  for (const auto version : {4u, 6u}) {
    Sink sink;
    aribtlv::Limits limits;
    limits.collection_policy = aribtlv::CollectionPolicy::Information;
    aribtlv::Demuxer parser(sink, limits);
    const size_t header = version == 4 ? 20 : 40;
    std::vector<uint8_t> ip(header + 8 + 48);
    if (version == 4) {
      ip[0] = 0x45;
      ip[3] = uint8_t(ip.size());
      ip[9] = 17;
      ip[12] = 1;
      ip[16] = 239;
    } else {
      ip[0] = 0x60;
      ip[5] = 56;
      ip[6] = 17;
      ip[8] = 1;
      ip[24] = 0xff;
    }
    ip[header + 1] = ip[header + 3] = 123;
    ip[header + 5] = 56;
    ip[header + 8] = 0x24;
    ip[header + 9] = 2;
    ip[header + 48] = 0xec;
    ip[header + 52] = 0x80;
    const auto type = version == 4 ? 1 : 2;
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 1u);
    CHECK_EQ(sink.ntp[0].flow.ip_version, version);
    CHECK_EQ(sink.ntp[0].flow.destination_port, 123u);
    CHECK_EQ(sink.ntp[0].header[40], 0xecu);
    CHECK_EQ(sink.ntp[0].header[44], 0x80u);
    CHECK_EQ(sink.ntp[0].input_offset, 0u);
    ip[header + 48] = ip[header + 52] = 0;
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 2u);
    CHECK_EQ(sink.ntp[1].header[40], 0u);
    CHECK_GT(sink.ntp[1].input_offset, 0u);
    ip[header + 8] = 0x21;
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 2u);
    ip[header + 8] = 0x24;
    ip[header + 5] = 55;
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 2u);
    CHECK_EQ(sink.snapshots, 0u);
    CHECK_EQ(sink.units, 0u);
  }
}

void file_evidence(const char *path) {
  struct FileSink final : aribtlv::Sink {
    uint64_t bindings = 0, ntp = 0, mpts = 0, timestamps = 0, extended = 0;
    uint64_t tag_absent = 0, tag_zero = 0, tag_nonzero = 0, units = 0, errors = 0;

    void onService(const aribtlv::ServiceInfo &) override {}

    void onTrack(const aribtlv::TrackInfo &) override {}

    void onAccessUnit(aribtlv::AccessUnit &&) override { ++units; }

    void onError(const aribtlv::Error &) override { ++errors; }

    void onFlowBinding(const aribtlv::FlowBinding &) override { ++bindings; }

    void onNtpObservation(const aribtlv::NtpObservation &) override { ++ntp; }

    void onMptSnapshot(const aribtlv::MptSnapshot &value) override {
      ++mpts;
      for (const auto &track : value.tracks) {
        if (!track.component_tag)
          ++tag_absent;
        else if (*track.component_tag == 0)
          ++tag_zero;
        else
          ++tag_nonzero;
      }
      for (const auto &timing : value.asset_timing) {
        timestamps += timing.timestamps.size();
        extended += timing.extended_timestamps.size();
      }
    }
  } sink;

  std::ifstream input(path, std::ios::binary);
  CHECK(input.good());
  aribtlv::Limits limits;
  limits.collection_policy = aribtlv::CollectionPolicy::Information;
  limits.collect_application_resources = false;
  aribtlv::Demuxer parser(sink, limits);
  std::array<uint8_t, 65536> bytes{};
  uint64_t read = 0;
  while (input.read(reinterpret_cast<char *>(bytes.data()), bytes.size()) || input.gcount()) {
    const auto count = static_cast<size_t>(input.gcount());
    parser.push(bytes.data(), count);
    read += count;
  }
  CHECK(input.eof());
  parser.flush();
  std::cout << "{\"bytes\":" << read << ",\"bindings\":" << sink.bindings << ",\"ntp\":" << sink.ntp
            << ",\"mpts\":" << sink.mpts << ",\"timestamps\":" << sink.timestamps
            << ",\"extended\":" << sink.extended << ",\"tag_absent\":" << sink.tag_absent
            << ",\"tag_zero\":" << sink.tag_zero << ",\"tag_nonzero\":" << sink.tag_nonzero
            << ",\"units\":" << sink.units << ",\"errors\":" << sink.errors << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 3 && std::string_view(argv[1]) == "file") {
    file_evidence(argv[2]);
    return 0;
  }
  CHECK_EQ(argc, 2);
  if (std::string_view(argv[1]) == "tag")
    tag_presence();
  else if (std::string_view(argv[1]) == "route")
    full_headers_expose_actual_routes();
  else if (std::string_view(argv[1]) == "timing")
    information_timing_precedes_media();
  else if (std::string_view(argv[1]) == "ntp")
    ntp_has_raw_provenance_without_media();
  else if (std::string_view(argv[1]) == "rebind")
    route_replacement_fences_fragment_assembly();
  else if (std::string_view(argv[1]) == "capacity")
    binding_capacity_and_reset_are_bounded();
  else if (std::string_view(argv[1]) == "capacity-union")
    route_and_payload_share_context_capacity();
  else if (std::string_view(argv[1]) == "lifetime")
    retained_timing_owns_nested_resource();
  else
    return 2;
}
