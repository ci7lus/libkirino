// SPDX-License-Identifier: MPL-2.0
#include "../../support/check.hpp"
#include "../../support/input_probe_fixture.hpp"
#include "../../support/mmt_evidence_fixture.hpp"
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
  bool require_binding = false;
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
    if (require_binding)
      CHECK(!bindings.empty());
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

using mmt_evidence_fixture::compressed;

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
    CHECK(sink.bindings[0].context == aribtlv::TransportContext{aribtlv::HcfbContext{0x123}});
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

void ordinary_udp_extracts_from_the_actual_flow() {
  for (const bool v6 : {false, true}) {
    Sink sink;
    sink.require_binding = true;
    aribtlv::Limits limits;
    limits.collection_policy = aribtlv::CollectionPolicy::Playback;
    limits.collect_application_resources = false;
    aribtlv::Demuxer parser(sink, limits);
    std::vector<uint8_t> wire;
    const auto add = [&](const std::vector<uint8_t> &payload) {
      auto ip = v6 ? input_test::ipv6(payload) : input_test::ipv4(payload);
      input_test::seal_udp_checksums(ip);
      input_test::append(wire, input_test::tlv(v6 ? 2 : 1, ip));
    };
    add(mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::video_mpt(101), 0x8000));
    for (uint32_t i = 0; i < 3; ++i) {
      const std::vector<uint8_t> mfu = i == 1 ? std::vector<uint8_t>{0, 0, 0, 3, 0x02, 0x01, 0x80}
                                              : std::vector<uint8_t>{0, 0, 0, 2, 0x46, 0x01};
      add(mmt_fixture::mmtp_packet(0xf300, i + 1, 100U << 16U, i == 0,
                                   mmt_fixture::mpu_payload(1, mfu)));
    }
    finish_packet(parser, wire);
    parser.flush();
    CHECK_EQ(sink.bindings.size(), 1u);
    CHECK(std::holds_alternative<aribtlv::OrdinaryUdpContext>(sink.bindings[0].context));
    CHECK(std::get<aribtlv::OrdinaryUdpContext>(sink.bindings[0].context).flow ==
          sink.bindings[0].flow);
    CHECK(!sink.bindings[0].compressed_mode);
    CHECK_EQ(sink.bindings[0].flow.ip_version, v6 ? 6u : 4u);
    CHECK_EQ(sink.bindings[0].input_offset, 0u);
    CHECK_EQ(sink.bindings[0].flow.source_port, 0x1234u);
    CHECK_EQ(sink.bindings[0].flow.destination_port, 5000u);
    CHECK_EQ(sink.snapshots, 1u);
    CHECK_GT(sink.units, 0u);
  }
}

void ordinary_udp_validates_before_admission() {
  for (const bool v6 : {false, true}) {
    for (unsigned defect = 0; defect < 9; ++defect) {
      Sink sink;
      aribtlv::Limits limits;
      limits.collection_policy = aribtlv::CollectionPolicy::Information;
      limits.max_contexts = 1;
      aribtlv::Demuxer parser(sink, limits);
      const auto message =
          mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::video_mpt(101), 0x8000);
      auto ip = v6 ? input_test::ipv6(message) : input_test::ipv4(message);
      const size_t header = v6 ? 40 : 20;
      if (defect == 7 && !v6) {
        ip.insert(ip.begin() + 20, {1, 1, 1, 0});
        ip[0] = 0x46;
        ip[2] = uint8_t(ip.size() >> 8);
        ip[3] = uint8_t(ip.size());
      }
      input_test::seal_udp_checksums(ip);
      if (defect == 1)
        ip.back() ^= 1;
      if (defect == 2)
        ip[header + 6] = ip[header + 7] = 0;
      if (defect == 3)
        ip[v6 ? 8 : 12] ^= 1;
      if (defect == 4)
        ip[v6 ? 6 : 9] = 6;
      if (defect == 5)
        ip[header + 5] ^= 1;
      if (defect == 6)
        ip[v6 ? 5 : 3] ^= 1;
      if (defect == 8) {
        if (v6)
          ip[6] = 44;
        else {
          ip[6] = 0x20;
          input_test::seal_udp_checksums(ip);
        }
      }
      finish_packet(parser, input_test::tlv(v6 ? 2 : 1, ip));
      const bool accepted = defect == 0 || defect == 7 || (defect == 2 && !v6);
      CHECK_EQ(sink.snapshots, size_t(accepted));
      CHECK_EQ(sink.bindings.size(), size_t(accepted));
      if (!accepted) {
        auto valid = v6 ? input_test::ipv6(message) : input_test::ipv4(message);
        input_test::seal_udp_checksums(valid);
        finish_packet(parser, input_test::tlv(v6 ? 2 : 1, valid));
        CHECK_EQ(sink.snapshots, 1u);
        CHECK_EQ(sink.bindings.size(), 1u);
        CHECK_GT(sink.bindings[0].input_offset, 0u);
        CHECK_EQ(sink.resource_errors, 0u);
      }
    }
  }
}

void ordinary_udp_keeps_flow_assembly_and_capacity_separate() {
  for (const bool v6 : {false, true}) {
    Sink sink;
    aribtlv::Limits limits;
    limits.collection_policy = aribtlv::CollectionPolicy::Information;
    limits.max_contexts = 2;
    aribtlv::Demuxer parser(sink, limits);
    const auto message = mmt_package_fixture::video_mpt(101);
    const auto split = message.size() / 2;
    const auto send = [&](uint16_t port, uint32_t sequence, uint8_t flags,
                          const std::vector<uint8_t> &part) {
      const auto payload = mmt_fixture::signalling_mmtp(sequence, flags, part, 0x8000);
      auto ip = v6 ? input_test::ipv6(payload) : input_test::ipv4(payload);
      const size_t header = v6 ? 40 : 20;
      ip[header] = uint8_t(port >> 8);
      ip[header + 1] = uint8_t(port);
      input_test::seal_udp_checksums(ip);
      finish_packet(parser, input_test::tlv(v6 ? 2 : 1, ip));
    };
    send(1000, 1, 0x40, {message.begin(), message.begin() + split});
    send(2000, 2, 0xc0, {message.begin() + split, message.end()});
    CHECK_EQ(sink.snapshots, 0u);
    CHECK_EQ(sink.bindings.size(), 2u);
    send(1000, 2, 0xc0, {message.begin() + split, message.end()});
    CHECK_EQ(sink.snapshots, 1u);
    CHECK_EQ(sink.bindings.size(), 2u);
    finish_packet(parser, compressed(1, 0x61, mmt_fixture::signalling_mmtp(1, 0, message, 0x8000)));
    CHECK_EQ(sink.snapshots, 1u);
    CHECK_GT(sink.resource_errors, 0u);
    parser.reset();
    send(3000, 1, 0, message);
    CHECK_EQ(sink.snapshots, 2u);
    CHECK_EQ(sink.bindings.size(), 3u);
    const auto selected = sink.bindings.back().context;
    parser.selectService(selected);
    send(4000, 1, 0, message);
    CHECK_EQ(sink.snapshots, 2u);
    CHECK_EQ(sink.bindings.size(), 3u);
    send(3000, 1, 0, message);
    CHECK_EQ(sink.snapshots, 3u);
    CHECK_EQ(sink.bindings.size(), 4u);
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
    input_test::seal_udp_checksums(ip);
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 1u);
    CHECK_EQ(sink.ntp[0].flow.ip_version, version);
    CHECK_EQ(sink.ntp[0].flow.destination_port, 123u);
    CHECK_EQ(sink.ntp[0].header[40], 0xecu);
    CHECK_EQ(sink.ntp[0].header[44], 0x80u);
    CHECK_EQ(sink.ntp[0].input_offset, 0u);
    ip[header + 48] = ip[header + 52] = 0;
    input_test::seal_udp_checksums(ip);
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 2u);
    CHECK_EQ(sink.ntp[1].header[40], 0u);
    CHECK_GT(sink.ntp[1].input_offset, 0u);
    ip[header + 8] = 0x21;
    input_test::seal_udp_checksums(ip);
    finish_packet(parser, mmt_fixture::tlv(uint8_t(type), ip));
    CHECK_EQ(sink.ntp.size(), 2u);
    ip[header + 8] = 0x24;
    ip[header + 5] = 55;
    input_test::seal_udp_checksums(ip);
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
    uint64_t plts = 0, packet_zero_plts = 0, advertisements = 0;

    void onService(const aribtlv::ServiceInfo &) override {}

    void onTrack(const aribtlv::TrackInfo &) override {}

    void onAccessUnit(aribtlv::AccessUnit &&) override { ++units; }

    void onError(const aribtlv::Error &) override { ++errors; }

    void onFlowBinding(const aribtlv::FlowBinding &) override { ++bindings; }

    void onNtpObservation(const aribtlv::NtpObservation &) override { ++ntp; }

    void onPackageListSnapshot(const aribtlv::PackageListSnapshot &value) override {
      ++plts;
      packet_zero_plts += value.source_packet_id == 0;
      advertisements += value.packages.size();
    }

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
            << ",\"mpts\":" << sink.mpts << ",\"plts\":" << sink.plts
            << ",\"packet_zero_plts\":" << sink.packet_zero_plts
            << ",\"advertisements\":" << sink.advertisements
            << ",\"timestamps\":" << sink.timestamps << ",\"extended\":" << sink.extended
            << ",\"tag_absent\":" << sink.tag_absent << ",\"tag_zero\":" << sink.tag_zero
            << ",\"tag_nonzero\":" << sink.tag_nonzero << ",\"units\":" << sink.units
            << ",\"errors\":" << sink.errors << "}\n";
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
  else if (std::string_view(argv[1]) == "ordinary") {
    ordinary_udp_extracts_from_the_actual_flow();
    ordinary_udp_validates_before_admission();
    ordinary_udp_keeps_flow_assembly_and_capacity_separate();
  } else if (std::string_view(argv[1]) == "timing")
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
