// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "failing_new.hpp"
#include "mmt/sample.hpp"
#include <array>
#include <iostream>
using namespace kirino::mmt;

static TrackConfiguration::View configuration_view(std::span<const uint8_t> codec,
                                                   std::span<const uint8_t> package,
                                                   std::span<const uint8_t> asset) {
  TrackConfiguration::View view{};
  view.description.track = {{20}, 42};
  view.description.service = {{20}, 7};
  view.description.observation = {{20}, 3};
  view.description.revision = 4;
  view.description.codec = KIRINO_CODEC_HEVC;
  view.description.kind = KIRINO_MEDIA_VIDEO;
  view.description.framing = KIRINO_PAYLOAD_ANNEX_B;
  view.description.time_base_num = 1;
  view.description.time_base_den = 60000;
  view.description.video.width = 3840;
  view.description.video.height = 2160;
  view.description.bit_depth = 10;
  view.context = kirino::mmt::HcfbContext{1};
  view.packet_id = 0xf300;
  view.codec = codec;
  view.package = package;
  view.asset = asset;
  return view;
}

static Sample::Header sample_header() {
  Sample::Header header{};
  header.observation = {{20}, 3};
  header.track = {{20}, 42};
  header.configuration_revision = 4;
  header.epoch = 1;
  header.pts = {2002, 60000, 1, true};
  header.dts = {-1001, 60000, 1, true};
  header.decode_order = 7;
  header.random_access = true;
  header.input_range = Range{50, 100};
  header.restart_candidate = 10;
  return header;
}

static void copied_data_and_shared_configuration_outlive_producers() {
  std::shared_ptr<const Sample> first, second;
  std::optional<Budget> meter;
  size_t configuration_bytes = 0, sample_bytes = 0;
  {
    Budget producer;
    meter.emplace(producer);
    std::vector<uint8_t> codec{1, 2}, package{0, 3}, asset{0, 4};
    std::vector<uint8_t> payload{0, 0, 1, 0x26, 1, 7}, resource{8, 9};
    auto view = configuration_view(codec, package, asset);
    std::array<uint8_t, 2> hdr{10, 11};
    std::array<TrackConfiguration::HDRView, 1> hdr_views{{{HDRKind::content_light, hdr}}};
    view.hdr = hdr_views;
    std::shared_ptr<const TrackConfiguration> configuration;
    CHECK_EQ(TrackConfiguration::copy(view, producer, configuration), KIRINO_OK);
    configuration_bytes = meter->usage().bytes;
    CHECK(configuration_bytes);
    std::array<Sample::ResourceView, 1> resources{{{1, 2, resource}}};
    Sample::BodyView body{payload, resources};
    CHECK_EQ(Sample::copy(sample_header(), configuration, body, producer, first), KIRINO_OK);
    sample_bytes = meter->usage().bytes - configuration_bytes;
    CHECK(sample_bytes);
    CHECK_EQ(Sample::copy(sample_header(), configuration, body, producer, second), KIRINO_OK);
    CHECK_EQ(meter->usage().bytes, configuration_bytes + 2 * sample_bytes);
    CHECK(first->configuration == second->configuration);
    codec.assign(2, 0xff);
    package.assign(2, 0xff);
    asset.assign(2, 0xff);
    payload.assign(6, 0xff);
    resource.assign(2, 0xff);
    hdr.fill(0xff);
  }
  CHECK_EQ(first->payload, (std::vector<uint8_t>{0, 0, 1, 0x26, 1, 7}));
  CHECK_EQ(first->resources[0].bytes, (std::vector<uint8_t>{8, 9}));
  CHECK_EQ(first->configuration->data.codec, (std::vector<uint8_t>{1, 2}));
  CHECK_EQ(first->configuration->data.transport.service.package, (std::vector<uint8_t>{0, 3}));
  CHECK_EQ(first->configuration->data.transport.asset, (std::vector<uint8_t>{0, 4}));
  CHECK_EQ(first->configuration->data.hdr[0].bytes, (std::vector<uint8_t>{10, 11}));
  const auto public_track = first->configuration->track_view();
  CHECK_EQ(public_track.id.value, first->header.track.value);
  CHECK_EQ(public_track.observation.acquisition_epoch, 3u);
  CHECK_EQ(public_track.configuration_revision, 4u);
  CHECK_EQ(public_track.transport.kind, KIRINO_TRANSPORT_MMT);
  CHECK_EQ(public_track.transport.value.mmt.context.kind, KIRINO_MMT_CONTEXT_HCFB);
  CHECK_EQ(public_track.transport.value.mmt.context.value.hcfb_cid, 1u);
  CHECK_EQ(public_track.transport.value.mmt.packet_id, 0xf300);
  CHECK_EQ(public_track.transport.value.mmt.package_id.size, 2u);
  CHECK_EQ(public_track.transport.value.mmt.package_id.data[1], 3);
  CHECK_EQ(public_track.transport.value.mmt.asset_id.data[1], 4);
  CHECK_EQ(public_track.codec_config[0], 1);
  CHECK_EQ(first->header.pts.value, 2002);
  CHECK_EQ(first->header.pts.timescale, 60000);
  CHECK_EQ(first->header.dts.value, -1001);
  CHECK(!first->header.duration.valid);
  CHECK_EQ(first->header.restart_candidate.value(), 10u);
  first.reset();
  CHECK_EQ(meter->usage().bytes, configuration_bytes + sample_bytes);
  second.reset();
  CHECK_EQ(meter->usage().bytes, 0u);
  CHECK_EQ(meter->usage().objects, 0u);
}

// A playback worker holds lane queues and a replay window of samples. The
// default aggregate cap must not refuse them before the sample cap does.
static void default_aggregate_admits_every_sample_the_sample_cap_allows() {
  Budget budget;
  std::array<uint8_t, 1> byte{1};
  auto view = configuration_view(byte, byte, byte);
  std::shared_ptr<const TrackConfiguration> configuration;
  CHECK_EQ(TrackConfiguration::copy(view, budget, configuration), KIRINO_OK);
  const auto cap = budget.limits().samples.objects;
  std::vector<std::shared_ptr<const Sample>> retained;
  retained.reserve(cap);
  for (size_t i = 0; i < cap; ++i) {
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, {}}, budget, sample), KIRINO_OK);
    retained.push_back(std::move(sample));
  }
  std::shared_ptr<const Sample> refused;
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, {}}, budget, refused), KIRINO_LIMIT);
  CHECK(!refused);
}

static void limits_and_stale_scope_refuse_without_a_published_owner() {
  Limits limits{};
  limits.samples.objects = 1;
  limits.max_payload_bytes = 8;
  limits.max_configuration_bytes = 4;
  Budget budget(limits);
  std::array<uint8_t, 1> byte{1};
  auto view = configuration_view(byte, byte, byte);
  std::shared_ptr<const TrackConfiguration> configuration;
  CHECK_EQ(TrackConfiguration::copy(view, budget, configuration), KIRINO_OK);
  const auto configured = budget.usage().bytes;
  std::shared_ptr<const Sample> first, refused;
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, {}}, budget, first), KIRINO_OK);
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, {}}, budget, refused), KIRINO_LIMIT);
  CHECK(!refused);
  first.reset();
  CHECK_EQ(budget.usage().bytes, configured);
  auto header = sample_header();
  header.observation.acquisition_epoch = 4;
  CHECK_EQ(Sample::copy(header, configuration, {byte, {}}, budget, refused), KIRINO_CANCELLED);
  header = sample_header();
  header.track.source.value = 99;
  CHECK_EQ(Sample::copy(header, configuration, {byte, {}}, budget, refused), KIRINO_INVALID_DATA);
  header = sample_header();
  header.configuration_revision = 5;
  CHECK_EQ(Sample::copy(header, configuration, {byte, {}}, budget, refused), KIRINO_INVALID_DATA);
  header = sample_header();
  header.duration = {0, 0, 1, true};
  CHECK_EQ(Sample::copy(header, configuration, {byte, {}}, budget, refused), KIRINO_INVALID_DATA);
  std::array<uint8_t, 9> oversized{};
  CHECK_EQ(Sample::copy(sample_header(), configuration, {oversized, {}}, budget, refused),
           KIRINO_LIMIT);
  CHECK(!refused);
  CHECK_EQ(budget.usage().bytes, configured);
  view.codec = oversized;
  std::shared_ptr<const TrackConfiguration> bad;
  CHECK_EQ(TrackConfiguration::copy(view, budget, bad), KIRINO_LIMIT);
  CHECK(!bad);
  CHECK_EQ(budget.usage().bytes, configured);
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, {}}, budget, first), KIRINO_OK);
}

static void zero_limits_remain_finite_and_resource_charges_are_aggregate() {
  Limits limits{};
  limits.samples = {0, 0};
  limits.caller_retention = {0, 0};
  limits.max_payload_bytes = 0;
  Budget budget(limits);
  std::array<uint8_t, 1> byte{1};
  auto view = configuration_view(byte, byte, byte);
  std::shared_ptr<const TrackConfiguration> configuration;
  CHECK_EQ(TrackConfiguration::copy(view, budget, configuration), KIRINO_OK);
  std::vector<std::shared_ptr<const Sample>> retained;
  bool refused = false;
  // Zero selects the finite default, so allocation must stop by that count.
  for (size_t i = 0; i <= budget.limits().samples.objects; ++i) {
    std::shared_ptr<const Sample> sample;
    const auto status = Sample::copy(sample_header(), configuration, {byte, {}}, budget, sample);
    if (status == KIRINO_LIMIT) {
      CHECK(!sample);
      refused = true;
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    retained.push_back(std::move(sample));
  }
  CHECK(!retained.empty());
  CHECK(refused);
  retained.clear();
  const auto configured = budget.usage().bytes;
  Budget foreign;
  std::shared_ptr<const Sample> sample;
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, {}}, foreign, sample),
           KIRINO_INVALID_DATA);
  CHECK_EQ(foreign.usage().bytes, 0u);
  CHECK_EQ(budget.usage().bytes, configured);

  limits = {};
  limits.captions.bytes = 2 * (sizeof(SubtitleResource) + 1);
  Budget captions(limits);
  CHECK_EQ(TrackConfiguration::copy(view, captions, configuration), KIRINO_OK);
  std::array<Sample::ResourceView, 1> resources{{{1, 1, byte}}};
  std::shared_ptr<const Sample> first, second;
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, resources}, captions, first),
           KIRINO_OK);
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, resources}, captions, second),
           KIRINO_OK);
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, resources}, captions, sample),
           KIRINO_LIMIT);
  CHECK(!sample);
  first.reset();
  CHECK_EQ(Sample::copy(sample_header(), configuration, {byte, resources}, captions, sample),
           KIRINO_OK);
}

static void failed_allocations_return_their_reservations() {
  auto parent = std::make_shared<kirino::storage::RetainedBudget>(128 * 1024);
  Budget budget({}, parent);
  std::array<uint8_t, 1> byte{1};
  std::array<uint8_t, 17> allocation{};
  auto view = configuration_view(allocation, byte, byte);
  std::shared_ptr<const TrackConfiguration> configuration;
  allocation_failure::arm(17);
  auto status = TrackConfiguration::copy(view, budget, configuration);
  allocation_failure::next_size = 0;
  CHECK_EQ(status, KIRINO_NO_MEMORY);
  CHECK(allocation_failure::match_count.load());
  CHECK(!configuration);
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
  CHECK_EQ(parent->usage().bytes, 0u);
  view.codec = byte;
  CHECK_EQ(TrackConfiguration::copy(view, budget, configuration), KIRINO_OK);
  const auto configured = budget.usage().bytes;
  std::shared_ptr<const Sample> sample;
  for (bool resource : {false, true}) {
    std::array<Sample::ResourceView, 1> resources{{{1, 2, allocation}}};
    Sample::BodyView body =
        resource ? Sample::BodyView{byte, resources} : Sample::BodyView{allocation, {}};
    allocation_failure::arm(17);
    status = Sample::copy(sample_header(), configuration, body, budget, sample);
    allocation_failure::next_size = 0;
    CHECK_EQ(status, KIRINO_NO_MEMORY);
    CHECK(allocation_failure::match_count.load());
    CHECK(!sample);
    CHECK_EQ(budget.usage().bytes, configured);
    CHECK_EQ(budget.usage().objects, 1u);
    CHECK_EQ(parent->usage().bytes, configured);
  }
}

static void replacing_the_output_keeps_borrowed_source_storage_alive() {
  Budget budget;
  std::array<uint8_t, 3> codec{1, 2, 3};
  std::array<uint8_t, 2> name{0, 4};
  auto view = configuration_view(codec, name, name);
  std::shared_ptr<const TrackConfiguration> configuration;
  CHECK_EQ(TrackConfiguration::copy(view, budget, configuration), KIRINO_OK);
  view.codec = configuration->data.codec;
  view.package = configuration->data.transport.service.package;
  view.asset = configuration->data.transport.asset;
  CHECK_EQ(TrackConfiguration::copy(view, budget, configuration), KIRINO_OK);
  CHECK_EQ(configuration->data.codec, (std::vector<uint8_t>{1, 2, 3}));
  CHECK_EQ(configuration->data.transport.asset, (std::vector<uint8_t>{0, 4}));
  std::array<uint8_t, 6> payload{0, 0, 1, 2, 3, 4};
  std::shared_ptr<const Sample> sample;
  CHECK_EQ(Sample::copy(sample_header(), configuration, {payload, {}}, budget, sample), KIRINO_OK);
  const auto configured = budget.usage().bytes;
  Sample::BodyView body{sample->payload, {}};
  CHECK_EQ(Sample::copy(sample_header(), configuration, body, budget, sample), KIRINO_OK);
  CHECK_EQ(sample->payload, (std::vector<uint8_t>{0, 0, 1, 2, 3, 4}));
  CHECK_EQ(budget.usage().bytes, configured);
  CHECK(budget.usage().peak_bytes > configured);
}

int main(int argc, char **) {
  try {
    if (argc > 1) {
      failed_allocations_return_their_reservations();
      std::cout << "PASS mmt_sample_allocation\n";
      return 0;
    }
    copied_data_and_shared_configuration_outlive_producers();
    limits_and_stale_scope_refuse_without_a_published_owner();
    default_aggregate_admits_every_sample_the_sample_cap_allows();
    zero_limits_remain_finite_and_resource_charges_are_aggregate();
    replacing_the_output_keeps_borrowed_source_storage_alive();
    std::cout << "PASS mmt_sample_ownership\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
