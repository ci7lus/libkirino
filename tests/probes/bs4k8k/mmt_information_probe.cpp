// SPDX-License-Identifier: MPL-2.0
#include "../../support/check.hpp"
#include "../../support/mmt_information_fixture.hpp"
#include <aribtlv/demuxer.hpp>
#include <memory_resource>
#include <span>
#include <string_view>

namespace {
constexpr size_t message_header = 5, section_header = 14;

aribtlv::Limits information_limits() {
  aribtlv::Limits limits;
  limits.collection_policy = aribtlv::CollectionPolicy::Information;
  limits.collect_application_resources = false;
  return limits;
}

using mmt_information_fixture::crc;
using mmt_information_fixture::seal;

struct Sink final : aribtlv::Sink {
  size_t events = 0;
  size_t authoritative_events = 0;
  size_t sections = 0, section_events = 0, service_tables = 0, time_tables = 0;
  size_t units = 0;
  size_t resource_errors = 0;
  uint16_t last_event = 0;

  void onService(const aribtlv::ServiceInfo &) override {}

  void onTrack(const aribtlv::TrackInfo &) override {}

  void onAccessUnit(aribtlv::AccessUnit &&) override { ++units; }

  void onError(const aribtlv::Error &error) override {
    if (error.code == aribtlv::ErrorCode::ResourceLimit)
      ++resource_errors;
  }

  void onEventInfo(const aribtlv::EventInfo &event) override {
    ++events;
    last_event = event.event_id;
  }

  void onMhEitSection(const aribtlv::MhEitSection &section) override {
    ++sections;
    section_events = section.events.size();
    authoritative_events += section.events.size();
    if (!section.events.empty())
      last_event = section.events.back().event_id;
  }

  void onMhSdtSnapshot(const aribtlv::MhSdtSnapshot &) override { ++service_tables; }

  void onMhTot(const aribtlv::MhTotInfo &) override { ++time_tables; }
};

auto wire(uint32_t sequence, const std::vector<uint8_t> &message) {
  auto bytes = mmt_fixture::signalling_tlv(sequence, 0, message);
  const auto boundary = mmt_fixture::tlv(0xff, {0xff, 0xff});
  bytes.insert(bytes.end(), boundary.begin(), boundary.end());
  return bytes;
}

size_t delivered(const std::vector<uint8_t> &message) {
  Sink sink;
  aribtlv::Demuxer parser(sink, information_limits());
  const auto bytes = wire(1, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  return sink.authoritative_events;
}

void checksum_only_corruption_is_rejected() {
  auto message = mmt_fixture::mh_eit_message();
  seal(message);
  CHECK_EQ(delivered(message), 1u);
  message.back() ^= 1;
  CHECK_EQ(delivered(message), 0u);
}

void malformed_later_event_cannot_publish_an_earlier_event() {
  auto message = mmt_fixture::mh_eit_message();
  message.insert(message.end() - 4, 0xff);
  seal(message);
  CHECK_EQ(delivered(message), 0u);
}

class RequestedBytes final : public std::pmr::memory_resource {
  size_t bytes_ = 0;
  static constexpr size_t limit = 256 * 1024;

  void *do_allocate(size_t bytes, size_t alignment) override {
    if (bytes > limit - bytes_)
      throw std::bad_alloc{};
    auto *result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    bytes_ += bytes;
    return result;
  }

  void do_deallocate(void *pointer, size_t bytes, size_t alignment) override {
    bytes_ -= bytes;
    std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
  }

  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
    return this == &other;
  }

public:
  size_t bytes() const { return bytes_; }
};

void repeated_information_reaches_consumers(unsigned table) {
  for (const auto policy : {aribtlv::CollectionPolicy::Information,
                            aribtlv::CollectionPolicy::Playback, aribtlv::CollectionPolicy::Full}) {
    auto resource = std::make_shared<RequestedBytes>();
    Sink sink;
    {
      auto limits = information_limits();
      limits.collection_policy = policy;
      aribtlv::Demuxer parser(sink, limits, resource);
      auto message = table == 0   ? mmt_fixture::mh_eit_message()
                     : table == 1 ? mmt_fixture::mh_sdt_message()
                                  : mmt_fixture::mh_tot_message();
      seal(message);
      size_t baseline = 0;
      for (uint32_t sequence = 1; sequence <= 1000; ++sequence) {
        const auto bytes = wire(sequence, message);
        parser.push(bytes.data(), bytes.size());
        if (sequence == 1) {
          baseline = resource->bytes();
          CHECK_EQ(table == 0   ? sink.sections
                   : table == 1 ? sink.service_tables
                                : sink.time_tables,
                   1u);
        }
        CHECK_LE(resource->bytes(), baseline + 16 * 1024);
      }
      parser.flush();
      const auto count = table == 0   ? sink.sections
                         : table == 1 ? sink.service_tables
                                      : sink.time_tables;
      CHECK_EQ(count, policy == aribtlv::CollectionPolicy::Full ? 1u : 1000u);
      if (table == 0)
        CHECK_EQ(sink.events, policy == aribtlv::CollectionPolicy::Full ? 1u : 0u);
      CHECK_EQ(sink.resource_errors, 0u);
    }
    CHECK_EQ(resource->bytes(), 0u);
  }
}

void later_pf_sections_do_not_retain_product_state() {
  for (const auto policy :
       {aribtlv::CollectionPolicy::Information, aribtlv::CollectionPolicy::Playback}) {
    auto resource = std::make_shared<RequestedBytes>();
    Sink sink;
    {
      auto limits = information_limits();
      limits.collection_policy = policy;
      aribtlv::Demuxer parser(sink, limits, resource);
      auto message = mmt_fixture::mh_eit_message();
      message[message_header + 6] = 2;
      message[message_header + 7] = message[message_header + 12] = 255;
      size_t baseline = 0;
      for (uint16_t i = 0; i < 1000; ++i) {
        message[message_header + 3] = uint8_t(i >> 8);
        message[message_header + 4] = uint8_t(i);
        seal(message);
        const auto bytes = wire(i + 1, message);
        parser.push(bytes.data(), bytes.size());
        if (!i)
          baseline = resource->bytes();
        CHECK_LE(resource->bytes(), baseline + 16 * 1024);
      }
      CHECK_EQ(sink.sections, 0u);
      CHECK_EQ(sink.events, 0u);
      message = mmt_fixture::mh_eit_message();
      seal(message);
      const auto wanted = wire(1001, message);
      parser.push(wanted.data(), wanted.size());
      parser.flush();
      CHECK_EQ(sink.sections, 1u);
      CHECK_EQ(sink.authoritative_events, 1u);
      CHECK_EQ(sink.events, 0u);
      CHECK_EQ(sink.resource_errors, 0u);
    }
    CHECK_EQ(resource->bytes(), 0u);
  }
  Sink generic;
  auto limits = information_limits();
  limits.collection_policy = aribtlv::CollectionPolicy::Full;
  aribtlv::Demuxer parser(generic, limits);
  auto message = mmt_fixture::mh_eit_message();
  message[message_header + 6] = 2;
  message[message_header + 7] = message[message_header + 12] = 255;
  seal(message);
  const auto bytes = wire(1, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(generic.sections, 1u);
  CHECK_EQ(generic.events, 1u);
}

void product_information_does_not_keep_a_second_catalog() {
  for (const auto policy :
       {aribtlv::CollectionPolicy::Information, aribtlv::CollectionPolicy::Playback}) {
    auto resource = std::make_shared<RequestedBytes>();
    Sink sink;
    {
      auto limits = information_limits();
      limits.collection_policy = policy;
      aribtlv::Demuxer parser(sink, limits, resource);
      size_t baseline = 0;
      for (uint16_t i = 0; i < 1000; ++i) {
        auto eit = mmt_fixture::mh_eit_message();
        eit[8] = uint8_t(i >> 8);
        eit[9] = uint8_t(i);
        auto sdt = mmt_fixture::mh_sdt_message();
        sdt[8] = uint8_t(i >> 8);
        sdt[9] = uint8_t(i);
        for (auto message : {eit, sdt, mmt_fixture::mh_tot_message()}) {
          seal(message);
          auto bytes = mmt_fixture::signalling_tlv(i + 1, 0, message, uint16_t(i + 1));
          const auto end = mmt_fixture::tlv(0xff, {0xff, 0xff});
          bytes.insert(bytes.end(), end.begin(), end.end());
          parser.push(bytes.data(), bytes.size());
        }
        if (!i)
          baseline = resource->bytes();
        CHECK_LE(resource->bytes(), baseline + 16 * 1024);
      }
      parser.flush();
      CHECK_EQ(sink.sections, 1000u);
      CHECK_EQ(sink.service_tables, 1000u);
      CHECK_EQ(sink.time_tables, 1000u);
      CHECK_EQ(sink.resource_errors, 0u);
    }
    CHECK_EQ(resource->bytes(), 0u);
  }
}

void healthy_event_replacement_reclaims_old_event_ids() {
  auto resource = std::make_shared<RequestedBytes>();
  Sink sink;
  {
    aribtlv::Demuxer parser(sink, information_limits(), resource);
    auto message = mmt_fixture::mh_eit_message();
    size_t baseline = 0;
    for (size_t i = 0; i < 1000; ++i) {
      message[message_header + section_header] = uint8_t(i >> 8);
      message[message_header + section_header + 1] = uint8_t(i);
      message[message_header + 5] = uint8_t(0xc1 | ((i % 32) << 1));
      seal(message);
      const auto bytes = wire(uint32_t(i + 1), message);
      parser.push(bytes.data(), bytes.size());
      if (!i)
        baseline = resource->bytes();
      CHECK_LE(resource->bytes(), baseline + 16 * 1024);
    }
    parser.flush();
    CHECK_EQ(sink.authoritative_events, 1000u);
    CHECK_EQ(sink.events, 0u);
    CHECK_EQ(sink.last_event, 999u);
  }
  CHECK_EQ(resource->bytes(), 0u);
}

void complete_empty_section_replaces_previous_events() {
  Sink sink;
  aribtlv::Demuxer parser(sink, information_limits());
  auto message = mmt_fixture::mh_eit_message();
  seal(message);
  auto bytes = wire(1, message);
  parser.push(bytes.data(), bytes.size());
  CHECK_EQ(sink.sections, 1u);
  CHECK_EQ(sink.section_events, 1u);
  message.resize(message_header + section_header + 4);
  message[message_header + 5] = 0xc9;
  seal(message);
  bytes = wire(2, message);
  parser.push(bytes.data(), bytes.size());
  parser.flush();
  CHECK_EQ(sink.sections, 2u);
  CHECK_EQ(sink.section_events, 0u);
}

void information_mode_does_not_assemble_media() {
  auto resource = std::make_shared<RequestedBytes>();
  Sink sink;
  {
    aribtlv::Demuxer parser(sink, information_limits(), resource);
    const auto initial = mmt_fixture::discovery_stream();
    parser.push(initial.data(), initial.size());
    const auto baseline = resource->bytes();
    const std::vector<uint8_t> large_fragment(60000, 0x55);
    for (uint32_t sequence = 1; sequence <= 20; ++sequence) {
      const auto payload =
          mmt_fixture::fragmented_mpu_payload(1, sequence == 1 ? 1 : 2, large_fragment);
      const auto bytes = mmt_fixture::tlv_for_mmtp(
          1, mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16U, sequence == 1, payload));
      parser.push(bytes.data(), bytes.size());
      CHECK_LE(resource->bytes(), baseline + 16 * 1024);
    }
    parser.flush();
    CHECK_EQ(sink.units, 0u);
  }
  CHECK_EQ(resource->bytes(), 0u);
}

void unwanted_messages_do_not_consume_signalling_slots() {
  auto resource = std::make_shared<RequestedBytes>();
  Sink sink;
  {
    aribtlv::Demuxer parser(sink, information_limits(), resource);
    const auto initial = mmt_fixture::discovery_stream();
    parser.push(initial.data(), initial.size());
    const auto baseline = resource->bytes();
    std::vector<uint8_t> continuation(60000, 0x55);
    continuation[0] = 0x03;
    for (uint16_t i = 0; i < 1000; ++i) {
      auto first = mmt_fixture::signalling_tlv(1, 0x40, {0x80}, uint16_t(0xa000 + i));
      auto last = mmt_fixture::signalling_tlv(2, 0xc0, continuation, uint16_t(0xa000 + i));
      parser.push(first.data(), first.size());
      parser.push(last.data(), last.size());
      CHECK_LE(resource->bytes(), baseline + 16 * 1024);
    }
    parser.flush();
    CHECK_EQ(sink.resource_errors, 0u);
  }
  CHECK_EQ(resource->bytes(), 0u);
}

void unwanted_aggregates_do_not_consume_signalling_slots() {
  auto resource = std::make_shared<RequestedBytes>();
  Sink sink;
  {
    aribtlv::Demuxer parser(sink, information_limits(), resource);
    const auto initial = mmt_fixture::discovery_stream();
    parser.push(initial.data(), initial.size());
    const auto baseline = resource->bytes();
    const auto message = mmt_fixture::data_transmission_message();
    std::vector<uint8_t> aggregate;
    mmt_fixture::append_u16(aggregate, message.size());
    aggregate.insert(aggregate.end(), message.begin(), message.end());
    for (uint16_t i = 0; i < 1000; ++i) {
      const auto bytes = mmt_fixture::signalling_tlv(1, 1, aggregate, uint16_t(0xa000 + i));
      parser.push(bytes.data(), bytes.size());
      CHECK_LE(resource->bytes(), baseline + 16 * 1024);
    }
    auto wanted = mmt_fixture::mh_eit_message();
    seal(wanted);
    mmt_fixture::append_u16(aggregate, wanted.size());
    aggregate.insert(aggregate.end(), wanted.begin(), wanted.end());
    const auto mixed = mmt_fixture::signalling_tlv(1, 1, aggregate, 0xb000);
    parser.push(mixed.data(), mixed.size());
    parser.flush();
    CHECK_EQ(sink.resource_errors, 0u);
    CHECK_EQ(sink.sections, 1u);
    CHECK_EQ(sink.section_events, 1u);
  }
  CHECK_EQ(resource->bytes(), 0u);
}

void unrequested_schedule_does_not_consume_signalling_slots(bool fragmented) {
  auto resource = std::make_shared<RequestedBytes>();
  Sink sink;
  {
    aribtlv::Demuxer parser(sink, information_limits(), resource);
    const auto initial = mmt_fixture::discovery_stream();
    parser.push(initial.data(), initial.size());
    const auto baseline = resource->bytes();
    auto message = mmt_fixture::mh_eit_message();
    message[message_header] = 0x8c;
    message[message_header + 13] = 0x8c;
    seal(message);
    for (uint16_t i = 0; i < 1000; ++i) {
      const auto pid = uint16_t(0xa000 + i);
      if (fragmented) {
        auto first = mmt_fixture::signalling_tlv(1, 0x40, {message[0]}, pid);
        auto last = mmt_fixture::signalling_tlv(2, 0xc0, {message.begin() + 1, message.end()}, pid);
        parser.push(first.data(), first.size());
        parser.push(last.data(), last.size());
      } else {
        auto bytes = mmt_fixture::signalling_tlv(1, 0, message, pid);
        parser.push(bytes.data(), bytes.size());
      }
      CHECK_LE(resource->bytes(), baseline + 16 * 1024);
    }
    parser.flush();
    CHECK_EQ(sink.resource_errors, 0u);
    CHECK_EQ(sink.sections, 0u);
  }
  CHECK_EQ(resource->bytes(), 0u);
}
} // namespace

int main(int argc, char **argv) {
  try {
    constexpr uint8_t check_value[]{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK_EQ(crc(check_value), 0x0376e6e7u);
    CHECK_EQ(argc, 2);
    const std::string_view mode(argv[1]);
    if (mode == "crc")
      checksum_only_corruption_is_rejected();
    else if (mode == "atomic")
      malformed_later_event_cannot_publish_an_earlier_event();
    else if (mode == "retention")
      healthy_event_replacement_reclaims_old_event_ids();
    else if (mode == "empty")
      complete_empty_section_replaces_previous_events();
    else if (mode == "collection")
      information_mode_does_not_assemble_media();
    else if (mode == "unwanted")
      unwanted_messages_do_not_consume_signalling_slots();
    else if (mode == "aggregated")
      unwanted_aggregates_do_not_consume_signalling_slots();
    else if (mode == "schedule")
      unrequested_schedule_does_not_consume_signalling_slots(false);
    else if (mode == "schedule-fragmented")
      unrequested_schedule_does_not_consume_signalling_slots(true);
    else if (mode == "repeat-eit")
      repeated_information_reaches_consumers(0);
    else if (mode == "repeat-sdt")
      repeated_information_reaches_consumers(1);
    else if (mode == "repeat-tot")
      repeated_information_reaches_consumers(2);
    else if (mode == "pf-later")
      later_pf_sections_do_not_retain_product_state();
    else if (mode == "single-owner")
      product_information_does_not_keep_a_second_catalog();
    else
      return 2;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
