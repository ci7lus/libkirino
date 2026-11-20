// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/parser.hpp"
#include "mmt_application_fixture.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include <aribtlv/types.hpp>
#include <future>
#include <iostream>
#include <set>
#include <thread>
using namespace kirino::mmt;

static std::vector<uint8_t> media_wire() {
  auto bytes = mmt_fixture::discovery_stream();
  mmt_fixture::append_video_access_unit(bytes, 1);
  const auto add = [&](uint16_t id, uint32_t sequence, const std::vector<uint8_t> &data) {
    auto packet =
        mmt_fixture::tlv_for_mmtp(1, mmt_fixture::mmtp_packet(id, sequence, 100U << 16U, true,
                                                              mmt_fixture::mpu_payload(1, data)));
    bytes.insert(bytes.end(), packet.begin(), packet.end());
  };
  add(0xf310, 1, {0x11, 0x22});
  add(0xf310, 2, {0x33, 0x44});
  add(0xf330, 1, {0x30, 0x01, 0x00, 0x01, 0x04, 0x00, 0x03, 0x10, 0x00, 0x03, 'a', 'b', 'c'});
  add(0xf330, 2, {0x30, 0x01, 0x01, 0x01, 0x10, 0x00, 0x03, 'd', 'e', 'f'});
  return bytes;
}

static auto collect(bool split) {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{101});
  Budget budget;
  Parser parser({{101}, 1}, ids, 1, budget);
  const auto wire = media_wire();
  if (split) {
    for (size_t i = 0; i < wire.size(); ++i)
      CHECK_EQ(parser.feed(std::span(wire).subspan(i, 1), i), KIRINO_OK);
  } else
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  std::vector<std::shared_ptr<const Sample>> samples;
  std::shared_ptr<const Sample> sample;
  KirinoStatus status;
  while ((status = parser.next(sample)) == KIRINO_OK)
    samples.push_back(std::move(sample));
  CHECK_EQ(status, KIRINO_END);
  CHECK_EQ(samples.size(), 4u);
  auto information = parser.information();
  CHECK(information);
  CHECK_EQ(information->inventory->services.size(), 1u);
  CHECK_EQ(information->inventory->tracks.size(), 3u);
  return samples;
}

static void sample_range_ends_at_its_last_fragment_before_delayed_emission() {
  for (const bool split : {false, true}) {
    const uint64_t base = 4096;
    auto wire = mmt_fixture::discovery_stream();
    const auto begin = base + wire.size();
    const auto append = [&](uint32_t sequence, bool rap, const std::vector<uint8_t> &nal) {
      const auto packet =
          mmt_fixture::tlv_for_mmtp(1, mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16U, rap,
                                                                mmt_fixture::mpu_payload(1, nal)));
      wire.insert(wire.end(), packet.begin(), packet.end());
    };
    append(1, true, {0, 0, 0, 2, 0x46, 0x01});
    append(2, false, {0, 0, 0, 3, 0x02, 0x01, 0x80});
    const auto end = base + wire.size();
    append(3, false, {0, 0, 0, 2, 0x46, 0x01});
    const auto parse_end = base + wire.size();
    input_test::pad_tlv(wire);
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{121});
    Budget budget;
    Parser parser({{121}, 1}, ids, 1, budget);
    if (split) {
      for (size_t i = 0; i < wire.size(); ++i)
        CHECK_EQ(parser.feed(std::span(wire).subspan(i, 1), base + i), KIRINO_OK);
    } else
      CHECK_EQ(parser.feed(wire, base), KIRINO_OK);
    CHECK_EQ(parser.finish(), KIRINO_OK);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_OK);
    CHECK(sample->header.input_range);
    CHECK_EQ(sample->header.input_range->begin, begin);
    CHECK_EQ(sample->header.input_range->end, end);
    CHECK_EQ(sample->header.parse_dependency_end.value(), parse_end);
    CHECK(sample->header.input_range->end < base + wire.size());
  }
}

static void delayed_picture_retains_the_completed_mapping_it_actually_uses() {
  for (const bool split : {false, true}) {
    constexpr uint64_t base = 4096;
    auto wire = mmt_fixture::signalling_tlv(1, 0, mmt_fixture::video_discovery_message(1));
    const auto media_begin = base + wire.size();
    for (uint32_t sequence : {1, 2}) {
      const std::vector<uint8_t> nal = sequence == 1
                                           ? std::vector<uint8_t>{0, 0, 0, 2, 0x46, 0x01}
                                           : std::vector<uint8_t>{0, 0, 0, 3, 0x02, 0x01, 0x80};
      const auto packet = mmt_fixture::tlv_for_mmtp(
          1, mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16U, sequence == 1,
                                      mmt_fixture::mpu_payload(1, nal)));
      wire.insert(wire.end(), packet.begin(), packet.end());
    }
    const auto media_end = base + wire.size();
    const auto mapping =
        mmt_fixture::signalling_tlv(2, 0, mmt_fixture::video_discovery_message(1, 101ULL << 32U));
    wire.insert(wire.end(), mapping.begin(), mapping.end());
    const auto dependency_end = base + wire.size();
    input_test::pad_tlv(wire);
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{122});
    Parser parser({{122}, 1}, ids, 1, Budget{});
    if (split) {
      for (size_t i = 0; i < wire.size(); ++i)
        CHECK_EQ(parser.feed(std::span(wire).subspan(i, 1), base + i), KIRINO_OK);
    } else
      CHECK_EQ(parser.feed(wire, base), KIRINO_OK);
    CHECK_EQ(parser.finish(), KIRINO_OK);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_OK);
    CHECK(sample->header.source_timing);
    CHECK_EQ(sample->header.source_timing->ntp, 101ULL << 32U);
    CHECK_EQ(sample->header.input_range->begin, media_begin);
    CHECK_EQ(sample->header.input_range->end, media_end);
    CHECK_EQ(sample->header.parse_dependency_end.value(), dependency_end);
    const auto &timing = *sample->header.source_timing;
    CHECK_EQ(timing.timestamp_receipt.range.begin, media_end);
    CHECK_EQ(timing.timestamp_receipt.range.end, dependency_end);
    CHECK_EQ(timing.timestamp_receipt.source_packet_id, 0xff02u);
    CHECK_EQ(timing.timestamp_receipt.table_version, 8u);
    CHECK_EQ(timing.extended_timestamp_receipt.range.begin, base);
    CHECK_EQ(timing.extended_timestamp_receipt.range.end, media_begin);
    CHECK_EQ(timing.sample_number.value(), 0u);
    CHECK(!timing.index_from_sample_number);
    const auto information = parser.information();
    CHECK_EQ(information->mpt_evidence.size(), 1u);
    CHECK_EQ(information->mpt_evidence[0]->input_range.begin, media_end);
    CHECK_EQ(information->mpt_evidence[0]->input_range.end, dependency_end);
  }
}

static void ordinary_flow_identity_survives_independent_acquisition_order() {
  for (const bool v6 : {false, true}) {
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{120});
    Budget first_budget, second_budget;
    Parser first({{120}, 1}, ids, 1, first_budget, Collection::information);
    Parser second({{120}, 2}, ids, 2, second_budget, Collection::information);
    const auto wire = [&](uint16_t port) {
      auto bytes = mmt_evidence_fixture::ordinary(
          v6, mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::video_mpt(101), 0x8000),
          port);
      input_test::pad_tlv(bytes);
      return bytes;
    };
    auto a = wire(1000), b = wire(2000);
    CHECK_EQ(first.feed(a, 0), KIRINO_OK);
    CHECK_EQ(first.feed(b, a.size()), KIRINO_OK);
    const auto held = first.information();
    CHECK_EQ(held->inventory->tracks.size(), 2u);
    const auto &track_a = held->inventory->tracks[0]->data;
    const auto &track_b = held->inventory->tracks[1]->data;
    CHECK(track_a.transport != track_b.transport);
    CHECK_EQ(second.feed(b, 0), KIRINO_OK);
    CHECK_EQ(second.feed(a, b.size()), KIRINO_OK);
    CHECK_EQ(ids->mmt_track(2, track_a.transport).id.value, track_a.description.track.value);
    CHECK_EQ(ids->mmt_track(2, track_b.transport).id.value, track_b.description.track.value);
    CHECK_EQ(second.reset({{120}, 3}), KIRINO_OK);
    CHECK_EQ(ids->mmt_track(2, track_a.transport).id.value, 0u);
    CHECK_EQ(ids->mmt_track(1, track_a.transport).id.value, track_a.description.track.value);
    CHECK_EQ(second.feed(b, 0), KIRINO_OK);
    CHECK_EQ(ids->mmt_track(2, track_b.transport).id.value, track_b.description.track.value);
    CHECK_EQ(ids->mmt_track(2, track_a.transport).id.value, 0u);
    first.cancel();
    CHECK_EQ(ids->mmt_track(2, track_b.transport).id.value, track_b.description.track.value);
    CHECK_EQ(std::get<OrdinaryUdpContext>(track_a.transport.service.context).flow.source_port,
             1000u);
  }
}

static void split_input_preserves_owned_samples() {
  const auto batch = collect(false), split = collect(true);
  for (size_t i = 0; i < batch.size(); ++i) {
    CHECK(batch[i]->payload == split[i]->payload);
    CHECK_EQ(batch[i]->configuration->data.description.codec,
             split[i]->configuration->data.description.codec);
    CHECK_EQ(batch[i]->header.configuration_revision, split[i]->header.configuration_revision);
    CHECK_EQ(batch[i]->header.pts.value, split[i]->header.pts.value);
    CHECK_EQ(batch[i]->header.pts.timescale, split[i]->header.pts.timescale);
    CHECK_EQ(batch[i]->header.dts.value, split[i]->header.dts.value);
    CHECK_EQ(batch[i]->header.dts.timescale, split[i]->header.dts.timescale);
    CHECK(batch[i]->header.input_range);
    CHECK(split[i]->header.input_range);
    CHECK_EQ(batch[i]->header.input_range->begin, split[i]->header.input_range->begin);
    CHECK_EQ(batch[i]->header.input_range->end, split[i]->header.input_range->end);
    CHECK(batch[i]->header.input_range->begin < batch[i]->header.input_range->end);
    CHECK_EQ(batch[i]->header.parse_dependency_end, split[i]->header.parse_dependency_end);
    CHECK(batch[i]->header.parse_dependency_end.value() >= batch[i]->header.input_range->end);
    if (batch[i]->configuration->data.description.codec == KIRINO_CODEC_B62) {
      CHECK(!batch[i]->header.source_timing);
      CHECK(!split[i]->header.source_timing);
    } else {
      CHECK(batch[i]->header.source_timing);
      CHECK(split[i]->header.source_timing);
      const auto &timing = *batch[i]->header.source_timing;
      const auto &split_timing = *split[i]->header.source_timing;
      CHECK_EQ(timing.ntp, 100ULL << 32U);
      CHECK_EQ(timing.ntp, split_timing.ntp);
      CHECK_EQ(timing.timescale, 180000u);
      CHECK_EQ(timing.pts_offset, batch[i]->header.pts.value);
      CHECK_EQ(timing.dts_offset, batch[i]->header.dts.value);
      CHECK_EQ(timing.access_unit_index, split_timing.access_unit_index);
      CHECK_EQ(timing.leap_indicator, 0u);
      CHECK_EQ(timing.applied_leap_correction, 0);
    }
    CHECK(!batch[i]->header.duration.valid);
    CHECK_EQ(batch[i]->configuration->data.description.time_base_den,
             batch[i]->header.pts.timescale);
  }
  const auto caption = std::find_if(batch.begin(), batch.end(), [](const auto &sample) {
    return sample->configuration->data.description.codec == KIRINO_CODEC_B62;
  });
  CHECK(caption != batch.end());
  CHECK_EQ((*caption)->header.subtitle_timing_mode.value(), 2u);
  CHECK_EQ((*caption)->configuration->data.description.component_tag, 0x1230u);
  CHECK((*caption)->configuration->data.description.subtitle);
  CHECK_EQ((*caption)->resources.size(), 1u);
  CHECK((*caption)->payload == std::vector<uint8_t>({'a', 'b', 'c'}));
  CHECK((*caption)->resources[0].bytes == std::vector<uint8_t>({'d', 'e', 'f'}));
}

static void admission_covers_pending_samples_and_borrowed_subtitle_storage() {
  for (const auto collection : {Collection::playback, Collection::information}) {
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{109});
    Budget budget;
    std::vector<CompressedStorage> projections;
    Parser parser({{109}, 1}, ids, 1, budget, collection, std::nullopt,
                  [&](const CompressedStorage &value) {
                    projections.push_back(value);
                    return KIRINO_OK;
                  });
    CHECK_EQ(parser.feed(media_wire(), 0), KIRINO_OK);
    CHECK_EQ(parser.finish(), KIRINO_OK);
    if (collection == Collection::information) {
      CHECK(projections.empty());
      CHECK_EQ(budget.usage(StorageKind::sample).peak_bytes, 0u);
      continue;
    }
    std::vector<std::shared_ptr<const Sample>> samples;
    std::shared_ptr<const Sample> sample;
    while (parser.next(sample) == KIRINO_OK)
      samples.push_back(std::move(sample));
    CHECK_EQ(samples.size(), projections.size());
    CHECK_EQ(samples.size(), 4u);
    size_t audio = 0, captions = 0;
    for (size_t i = 0; i < samples.size(); ++i) {
      const auto &current = *samples[i];
      const auto kind = current.configuration->data.description.kind;
      const auto &projection = projections[i];
      CHECK_EQ(projection.kind, kind);
      size_t objects = 1;
      size_t minimum = current.storage_bytes() + current.configuration->storage_bytes() +
                       sizeof(aribtlv::AccessUnit) + current.payload.size() +
                       current.resources.size() *
                           (sizeof(aribtlv::SubtitleResource) + sizeof(Sample::ResourceView));
      for (const auto &resource : current.resources)
        minimum += resource.bytes.size();
      for (size_t j = 0; j < i; ++j) {
        if (samples[j]->configuration->data.description.kind != kind)
          continue;
        minimum += samples[j]->storage_bytes() + samples[j]->configuration->storage_bytes();
        ++objects;
      }
      CHECK_EQ(projection.objects, objects);
      CHECK(projection.bytes >= minimum);
      if (kind == KIRINO_MEDIA_AUDIO)
        ++audio;
      if (kind == KIRINO_MEDIA_CAPTION) {
        ++captions;
        CHECK_EQ(current.resources.size(), 1u);
      }
    }
    CHECK_EQ(audio, 2u);
    CHECK_EQ(captions, 1u);
  }
}

static void cancel_reset_and_retained_owners_are_independent() {
  Budget budget;
  std::shared_ptr<const Sample> retained;
  std::shared_ptr<const Information> information;
  {
    auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{102});
    Parser parser({{102}, 1}, ids, 1, budget);
    const auto wire = media_wire();
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
    CHECK_EQ(parser.next(retained), KIRINO_OK);
    information = parser.information();
    const auto first_id = retained->header.track.value;
    const auto revision = retained->header.configuration_revision;
    parser.cancel();
    std::shared_ptr<const Sample> output = retained;
    CHECK_EQ(parser.next(output), KIRINO_CANCELLED);
    CHECK(!output);
    CHECK(!parser.information());
    CHECK_EQ(parser.finish(), KIRINO_CANCELLED);
    CHECK_EQ(parser.reset({{102}, 2}), KIRINO_OK);
    CHECK_EQ(parser.next(output), KIRINO_AGAIN);
    const auto media_only = std::span(wire).subspan(mmt_fixture::discovery_stream().size());
    CHECK_EQ(parser.feed(media_only, 10000), KIRINO_OK);
    CHECK_EQ(parser.finish(), KIRINO_OK);
    CHECK_EQ(parser.next(output), KIRINO_END);
    CHECK_EQ(parser.reset({{102}, 3}), KIRINO_OK);
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
    CHECK_EQ(parser.next(output), KIRINO_OK);
    CHECK_EQ(output->header.track.value, first_id);
    CHECK(output->header.configuration_revision != revision);
    CHECK_EQ(output->header.observation.acquisition_epoch, 3u);
    CHECK_EQ(retained->header.observation.acquisition_epoch, 1u);
  }
  CHECK(!retained->payload.empty());
  CHECK_EQ(information->inventory->tracks.size(), 3u);
  CHECK_GT(budget.usage().bytes, 0u);
  retained.reset();
  information.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(budget.usage().objects, 0u);
}

static void temporary_shortage_and_partial_eof_do_not_fabricate_samples() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{103});
  Parser parser({{103}, 1}, ids, 1, Budget{});
  const auto wire = media_wire();
  const auto discovery_size = mmt_fixture::discovery_stream().size();
  CHECK_EQ(parser.feed(std::span(wire).first(discovery_size + 3), 0), KIRINO_OK);
  std::shared_ptr<const Sample> output;
  CHECK_EQ(parser.next(output), KIRINO_AGAIN);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.next(output), KIRINO_END);
  CHECK_EQ(parser.reset({{103}, 2}), KIRINO_OK);
  CHECK_EQ(parser.feed(std::span(wire).first(discovery_size), 0), KIRINO_OK);
  auto first = parser.information();
  CHECK_EQ(parser.feed(std::span(wire).first(discovery_size), discovery_size), KIRINO_OK);
  CHECK(parser.information() == first);
  CHECK_EQ(parser.next(output), KIRINO_AGAIN);
  CHECK_EQ(parser.feed(std::span(wire).subspan(discovery_size), discovery_size * 2), KIRINO_OK);
  CHECK_EQ(parser.next(output), KIRINO_OK);
}

static void admission_and_coordinate_failures_are_terminal() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{104});
  Limits limits;
  limits.samples.objects = 1;
  Budget budget(limits);
  {
    Parser parser({{104}, 1}, ids, 1, budget);
    CHECK_EQ(parser.feed(media_wire(), 0), KIRINO_LIMIT);
    CHECK(!parser.information());
    std::shared_ptr<const Sample> output;
    CHECK_EQ(parser.next(output), KIRINO_LIMIT);
    CHECK_EQ(parser.finish(), KIRINO_LIMIT);
    CHECK_EQ(parser.reset({{104}, 2}), KIRINO_OK);
    const std::array<uint8_t, 1> byte{0x7f};
    CHECK_EQ(parser.feed(byte, 0), KIRINO_OK);
    CHECK_EQ(parser.feed(byte, 2), KIRINO_INVALID_DATA);
    CHECK_EQ(parser.feed(byte, 1), KIRINO_INVALID_DATA);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void missing_video_fragment_does_not_stop_audio() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{105});
  Parser parser({{105}, 1}, ids, 1, Budget{});
  auto wire = mmt_fixture::discovery_stream();
  const auto add = [&](uint16_t pid, uint32_t sequence, const std::vector<uint8_t> &payload) {
    auto packet = mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(pid, sequence, 100U << 16U, true, payload));
    wire.insert(wire.end(), packet.begin(), packet.end());
  };
  add(0xf300, 1, mmt_fixture::fragmented_mpu_payload(1, 1, {0, 0, 0, 3, 2}));
  add(0xf310, 1, mmt_fixture::mpu_payload(1, {0x11, 0x22}));
  add(0xf300, 3, mmt_fixture::fragmented_mpu_payload(1, 3, {1, 0x80}));
  add(0xf310, 2, mmt_fixture::mpu_payload(1, {0x33, 0x44}));
  CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  std::shared_ptr<const Sample> sample;
  size_t audio = 0;
  KirinoStatus status;
  while ((status = parser.next(sample)) == KIRINO_OK) {
    CHECK_EQ(sample->configuration->data.description.codec, KIRINO_CODEC_AAC_LATM);
    ++audio;
  }
  CHECK_EQ(status, KIRINO_END);
  CHECK_EQ(audio, 2u);
  const auto errors = parser.diagnostics();
  CHECK_GT(errors.malformed + errors.discontinuities, 0u);
}

static void mpt_replacement_is_package_scoped_and_preserves_old_roots() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{106});
  Parser parser({{106}, 1}, ids, 1, Budget{});
  const auto initial = mmt_fixture::discovery_stream();
  CHECK_EQ(parser.feed(initial, 0), KIRINO_OK);
  auto original = parser.information();
  const auto audio = original->inventory->tracks[1];
  const auto video = original->inventory->tracks[0];
  auto changed_message = mmt_fixture::video_discovery_message(1);
  auto replacement = mmt_fixture::signalling_tlv(3, 0, changed_message);
  CHECK_EQ(parser.feed(replacement, initial.size()), KIRINO_OK);
  auto replaced = parser.information();
  CHECK_EQ(replaced->inventory->tracks.size(), 1u);
  CHECK_EQ(original->inventory->tracks.size(), 3u);
  CHECK_EQ(replaced->inventory->tracks[0]->data.description.track.value,
           video->data.description.track.value);
  CHECK(replaced->inventory->tracks[0]->data.description.revision !=
        video->data.description.revision);
  CHECK_EQ(ids->mmt_track(1, audio->data.transport).id.value, 0u);
  const std::array<uint8_t, 4> package_pattern{0xfc, 2, 0, 0x65};
  auto package = std::search(changed_message.begin(), changed_message.end(),
                             package_pattern.begin(), package_pattern.end());
  CHECK(package != changed_message.end());
  package[3] = 0x66;
  auto rebound = mmt_fixture::signalling_tlv(4, 0, changed_message);
  CHECK_EQ(parser.feed(rebound, initial.size() + replacement.size()), KIRINO_OK);
  auto current = parser.information();
  CHECK_EQ(current->inventory->services.size(), 2u);
  CHECK_EQ(current->inventory->tracks.size(), 2u);
  CHECK_EQ(current->inventory->services[0].transport.package.back(), 0x65u);
  CHECK_EQ(current->inventory->services[1].transport.package.back(), 0x66u);
  CHECK(current->inventory->tracks[1]->data.description.track.value !=
        video->data.description.track.value);
  CHECK_EQ(ids->mmt_track(1, video->data.transport).id.value, video->data.description.track.value);
  CHECK_EQ(video->data.transport.service.package.back(), 0x65u);
  std::vector<uint8_t> media;
  mmt_fixture::append_video_access_unit(media, 1);
  CHECK_EQ(parser.feed(media, initial.size() + replacement.size() + rebound.size()), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  std::set<uint64_t> delivered;
  std::shared_ptr<const Sample> sample;
  while (parser.next(sample) == KIRINO_OK)
    delivered.insert(sample->header.track.value);
  CHECK_EQ(delivered.size(), 2u);
  for (const auto &track : current->inventory->tracks)
    CHECK(delivered.contains(track->data.description.track.value));
}

static void failed_replacement_publishes_no_partial_information() {
  Limits limits;
  Budget budget(limits);
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{107});
  {
    Parser parser({{107}, 1}, ids, 1, budget);
    const auto initial = mmt_fixture::discovery_stream();
    CHECK_EQ(parser.feed(initial, 0), KIRINO_OK);
    auto original = parser.information();
    auto pressure =
        budget.reserve(StorageKind::catalog, budget.available_bytes(StorageKind::catalog));
    auto replacement = mmt_fixture::signalling_tlv(3, 0, mmt_fixture::video_discovery_message(1));
    CHECK_EQ(parser.feed(replacement, initial.size()), KIRINO_LIMIT);
    CHECK(!parser.information());
    CHECK_EQ(original->inventory->tracks.size(), 3u);
    CHECK_EQ(original->inventory->tracks[0]->data.transport.service.package.back(), 0x65u);
    CHECK_EQ(ids->mmt_track(1, original->inventory->tracks[0]->data.transport).id.value, 0u);
    CHECK_LE(budget.usage(StorageKind::catalog).objects, limits.catalog.objects);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void oversized_access_unit_is_refused() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{108});
  Limits limits;
  limits.max_payload_bytes = 8;
  Budget budget(limits);
  {
    Parser parser({{108}, 1}, ids, 1, budget);
    CHECK_EQ(parser.feed(media_wire(), 0), KIRINO_LIMIT);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_LIMIT);
    CHECK(!sample);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void cancellation_stops_cpu_parsing_at_bounded_feed_units() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{109});
  Parser parser({{109}, 1}, ids, 1, Budget{});
  std::vector<uint8_t> wire;
  for (size_t i = 0; i < 65536; ++i)
    wire.insert(wire.end(), {0x7f, 0xff, 0, 0});
  std::promise<void> fed;
  auto first_feed = fed.get_future();
  auto worker = std::async(std::launch::async, [&] {
    uint64_t offset = 0;
    auto status = parser.feed(wire, offset);
    fed.set_value();
    while (status == KIRINO_OK) {
      offset += wire.size();
      status = parser.feed(wire, offset);
    }
    return status;
  });
  first_feed.wait();
  parser.cancel();
  CHECK(worker.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK_EQ(worker.get(), KIRINO_CANCELLED);
}

static void information_collection_preserves_budget_for_metadata() {
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{110});
  Limits limits;
  limits.parser.bytes = 256 * 1024;
  Budget budget(limits);
  {
    Parser parser({{110}, 1}, ids, 1, budget, Collection::information);
    const auto initial = mmt_fixture::discovery_stream();
    CHECK_EQ(parser.feed(initial, 0), KIRINO_OK);
    uint64_t offset = initial.size();
    const std::vector<uint8_t> fragment(60000, 0x55);
    for (uint32_t sequence = 1; sequence <= 20; ++sequence) {
      const auto payload = mmt_fixture::fragmented_mpu_payload(1, sequence == 1 ? 1 : 2, fragment);
      const auto bytes = mmt_fixture::tlv_for_mmtp(
          1, mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16U, sequence == 1, payload));
      CHECK_EQ(parser.feed(bytes, offset), KIRINO_OK);
      offset += bytes.size();
    }
    CHECK_EQ(parser.finish(), KIRINO_OK);
    auto information = parser.information();
    CHECK(information);
    CHECK_EQ(information->inventory->tracks.size(), 3u);
    std::shared_ptr<const Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_END);
    CHECK_EQ(parser.diagnostics().resource_limits, 0u);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void repeated_real_diagnostics_are_not_throttled() {
  auto wire = mmt_fixture::signalling_tlv(1, 0, mmt_fixture::video_discovery_message(1));
  for (uint32_t sequence = 1; sequence <= 5; ++sequence) {
    const auto packet =
        mmt_fixture::tlv_for_mmtp(1, mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16, false,
                                                              mmt_fixture::mpu_payload(1, {0})));
    wire.insert(wire.end(), packet.begin(), packet.end());
  }
  input_test::pad_tlv(wire);
  auto ids = std::make_shared<kirino::catalog::Identities>(KirinoSourceID{124});
  Parser parser({{124}, 1}, ids, 1, Budget{});
  CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
  CHECK_EQ(parser.finish(), KIRINO_OK);
  CHECK_EQ(parser.diagnostics().malformed, 5u);
}

namespace app = mmt_application_fixture;

struct ApplicationCapture final : ApplicationSink {
  std::vector<std::optional<ApplicationRoute>> routes;
  std::vector<MhAit> tables;

  void on_application_route(const std::optional<ApplicationRoute> &route) noexcept override {
    routes.push_back(route);
  }

  bool on_mh_ait(const MhAit &table, std::span<const uint8_t>) noexcept override {
    tables.push_back(table);
    return true;
  }
};

struct ApplicationInput {
  std::shared_ptr<kirino::catalog::Identities> ids =
      std::make_shared<kirino::catalog::Identities>(KirinoSourceID{151});
  ApplicationCapture sink;
  Parser parser;
  uint64_t offset = 0;

  explicit ApplicationInput(Collection collection = Collection::information)
      : parser({{151}, 1}, ids, 1, Budget{}, collection, kirino::selection::Automatic{}) {}

  void send(app::Bytes bytes) {
    input_test::pad_tlv(bytes);
    CHECK_EQ(parser.feed(bytes, offset), KIRINO_OK);
    offset += bytes.size();
  }

  void signal(uint32_t seq, const app::Bytes &message, uint16_t packet, uint16_t cid = 1,
              uint8_t fragment = 0, uint8_t address = 1) {
    send(app::signal(seq, message, packet, cid, fragment, address));
  }

  void mpt(uint32_t seq, const app::Bytes &message, uint8_t address = 1) {
    signal(seq, message, app::mpt_packet, 1, 0, address);
  }

  KirinoServiceID attach() {
    auto service = parser.information()->inventory->services.front().id;
    parser.set_application_sink(&sink, service);
    return service;
  }
};

static void type2_uses_only_the_selected_package_mpt_and_current_mh_ait() {
  ApplicationInput input;
  auto program = app::declaration(app::ait_packet + 1);
  program[3] = 0x2f; // first descriptor declares another application format
  app::append(program, app::declaration());
  app::append(program, app::declaration(app::ait_packet + 2)); // later HTML5 declaration is ignored
  const auto selected = app::mpt(std::move(program));
  const auto version31 = app::ait(app::application_descriptors());
  input.mpt(1, selected);
  const auto service = input.attach();
  input.signal(1, version31, app::ait_packet);
  CHECK(input.sink.tables.empty());
  input.signal(1, app::mpt(app::declaration(), 8, app::other_package), app::other_mpt_packet, 2, 0,
               2);
  input.signal(2, version31, app::ait_packet, 2, 0, 2);
  CHECK(input.sink.tables.empty());
  input.mpt(2, selected); // identical MPT is accepted after the request
  CHECK(!input.sink.routes.empty());
  CHECK(input.sink.routes.back());
  CHECK_EQ(input.sink.routes.back()->service.value, service.value);
  CHECK_EQ(input.sink.routes.back()->ait_packet, app::ait_packet);
  CHECK(!input.sink.routes.back()->dt_message_flag);
  CHECK(!input.sink.routes.back()->dt_packet);
  input.signal(3, version31, app::ait_packet, 2, 0, 2);
  CHECK(input.sink.tables.empty());

  auto corrupt = version31;
  corrupt.back() ^= 1;
  input.signal(4, corrupt, app::ait_packet);
  input.signal(5, app::ait(app::application_descriptors(), 31, 1, false), app::ait_packet);
  input.signal(6, app::ait(app::application_descriptors(), 31, 1, true, 0, 1), app::ait_packet);
  input.signal(7, app::ait(app::application_descriptors(), 31, 1, true, 1, 1, {0, 0, 0}),
               app::ait_packet);
  input.signal(8, {version31.begin(), version31.begin() + 11}, app::ait_packet, 1, 1);
  input.signal(10, {version31.begin() + 11, version31.end()}, app::ait_packet, 1, 3);
  CHECK(input.sink.tables.empty());

  input.signal(11, {version31.begin(), version31.begin() + 1}, app::ait_packet, 1, 1);
  input.signal(12, {version31.begin() + 1, version31.begin() + 10}, app::ait_packet, 1, 2);
  input.signal(13, {version31.begin() + 10, version31.end()}, app::ait_packet, 1, 3);
  CHECK_EQ(input.sink.tables.size(), 1u);
  const auto &first = input.sink.tables.front();
  CHECK_EQ(first.version, 31);
  CHECK_EQ(first.applications.size(), 1u);
  const auto &application = first.applications.front();
  CHECK_EQ(application.organization_id, 0x1234);
  CHECK_EQ(application.application_id, 0x01020304u);
  CHECK_EQ(application.control_code, 1);
  CHECK_EQ(application.present_application_priority, std::optional(true));
  CHECK_EQ(application.profiles.size(), 1u);
  CHECK_EQ(application.profiles.front().id, 0x0010);
  CHECK_EQ(application.profiles.front().major, 1);
  CHECK_EQ(application.permission_state, ApplicationPermissionState::declared);
  CHECK_EQ(application.permissions.size(), 1u);
  CHECK_EQ(application.permissions.front().bitmap, 0x0020);
  CHECK(application.permissions.front().managed_urls.empty());
  const auto *entry = application.entry(*input.sink.routes.back());
  CHECK(entry);
  CHECK_EQ(std::get<HttpApplicationEntry>(*entry).url, app::http_url);

  input.signal(14, version31, app::ait_packet);
  input.signal(15, app::ait({}, 31, 4), app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);
  auto sdt = mmt_fixture::mh_sdt_message();
  mmt_information_fixture::seal(sdt);
  const auto kill = app::ait({}, 0, 4);
  app::Bytes aggregate;
  app::append_u16(aggregate, sdt.size());
  app::append(aggregate, sdt);
  app::append_u16(aggregate, kill.size());
  app::append(aggregate, kill);
  input.send(mmt_fixture::signalling_tlv(16, 1, aggregate, app::ait_packet));
  CHECK(!input.parser.information()->descriptions.empty());
  CHECK_EQ(input.sink.tables.size(), 2u);
  CHECK_EQ(input.sink.tables.back().version, 0);
  CHECK_EQ(input.sink.tables.back().applications.front().control_code, 4);
  CHECK_EQ(input.sink.tables.back().applications.front().permission_state,
           ApplicationPermissionState::missing);
  CHECK(!input.sink.tables.back().applications.front().entry(*input.sink.routes.back()));
}

static void dt_only_changes_preserve_control_and_reproject_the_entry() {
  ApplicationInput input(Collection::playback);
  input.mpt(1, app::mpt(app::declaration()));
  const auto service = input.attach();
  input.mpt(2, app::mpt(app::declaration()));
  CHECK(input.sink.routes.back());
  const auto old_route = *input.sink.routes.back();
  const auto broadcast = app::ait(app::application_descriptors(true));
  input.signal(1, broadcast, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);
  CHECK(!input.sink.tables.front().applications.front().entry(old_route));
  auto video = app::Bytes{};
  mmt_fixture::append_video_access_unit(video, 1);
  input.send(video);
  const auto track = input.parser.information()->inventory->tracks.front();

  const auto enabled = app::mpt(app::declaration(app::ait_packet, app::dt_packet), 9);
  input.mpt(3, enabled);
  CHECK_EQ(input.parser.information()->inventory->tracks.front(), track);
  CHECK(input.sink.routes.back());
  const auto new_route = *input.sink.routes.back();
  CHECK(old_route.same_ait_source(new_route));
  CHECK(new_route.dt_message_flag);
  CHECK_EQ(new_route.dt_packet, app::dt_packet);
  const auto *entry = input.sink.tables.front().applications.front().entry(new_route);
  CHECK(entry);
  CHECK_EQ(std::get<BroadcastApplicationEntry>(*entry).base_directory, app::base_directory);
  CHECK_EQ(std::get<BroadcastApplicationEntry>(*entry).initial_path, app::broadcast_path);
  input.mpt(4, app::mpt(app::declaration(), 9)); // conflicting same-version MPT
  CHECK_EQ(input.sink.routes.back(), new_route);
  input.signal(2, broadcast, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);

  input.signal(3, app::ait(app::application_descriptors(), 0, 1, true, 0, 0), app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 2u);
  CHECK_EQ(std::get<HttpApplicationEntry>(
               *input.sink.tables.back().applications.front().entry(new_route))
               .url,
           app::http_url);
  auto malformed = app::declaration();
  malformed[3] = 0x10;
  malformed.resize(4);
  malformed[2] = 1;
  input.mpt(5, app::mpt(malformed, 10));
  CHECK(!input.sink.routes.back());
  CHECK_EQ(input.parser.information()->inventory->tracks.front(), track);
  CHECK_EQ(input.parser.selection_info().selected_service.value, service.value);

  auto sdt = mmt_fixture::mh_sdt_message();
  mmt_information_fixture::seal(sdt);
  input.signal(1, sdt, 0x8004);
  CHECK(!input.parser.information()->descriptions.empty());
  input.parser.set_application_sink(nullptr, {});
  input.mpt(6, app::mpt(app::declaration(), 11));
  input.signal(4, app::ait(app::application_descriptors(), 1), app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 2u);
  CHECK_EQ(input.parser.finish(), KIRINO_OK);
  std::shared_ptr<const Sample> sample;
  CHECK_EQ(input.parser.next(sample), KIRINO_OK);
  CHECK_EQ(sample->configuration->data.description.service.value, service.value);
}

static void route_replacement_discards_old_fragment_and_same_flow_package_ambiguity() {
  ApplicationInput input;
  const auto mpt = app::mpt(app::declaration());
  const auto ait = app::ait(app::application_descriptors(), 0, 1, true, 0, 0);
  const auto first = app::Bytes(ait.begin(), ait.begin() + 11);
  const auto last = app::Bytes(ait.begin() + 11, ait.end());
  input.mpt(1, mpt);
  input.attach();
  input.signal(1, first, app::ait_packet, 1, 1); // first fragment before MPT
  input.mpt(2, mpt);
  input.signal(2, last, app::ait_packet, 1, 3);
  CHECK(input.sink.tables.empty());

  input.signal(3, first, app::ait_packet, 1, 1);
  input.mpt(3, app::mpt(app::declaration(app::ait_packet + 1), 9));
  CHECK_EQ(input.sink.routes.back()->ait_packet, app::ait_packet + 1);
  input.mpt(4, app::mpt(app::declaration(), 10));
  input.signal(4, last, app::ait_packet, 1, 3);
  CHECK(input.sink.tables.empty());

  input.signal(5, first, app::ait_packet, 1, 1);
  const auto flow_generation = input.sink.routes.back()->flow_generation;
  input.mpt(1, mpt, 2);
  CHECK(input.sink.routes.back());
  CHECK_GT(input.sink.routes.back()->flow_generation, flow_generation);
  input.signal(6, last, app::ait_packet, 1, 3, 2);
  CHECK(input.sink.tables.empty());

  input.signal(7, first, app::ait_packet, 1, 1, 2);
  input.signal(1,
               mmt_package_fixture::package_list(1, {{app::service_package, app::mpt_packet},
                                                     {app::other_package, app::other_mpt_packet}}),
               0, 1, 0, 2);
  input.signal(1, app::mpt(app::declaration(), 8, app::other_package), app::other_mpt_packet, 1, 0,
               2);
  CHECK(!input.sink.routes.back());
  input.signal(2, mmt_package_fixture::package_list(2, {{app::service_package, app::mpt_packet}}),
               0, 1, 0, 2);
  CHECK(input.sink.routes.back());
  input.signal(8, last, app::ait_packet, 1, 3, 2);
  CHECK(input.sink.tables.empty());
  input.signal(9, ait, app::ait_packet, 1, 0, 2);
  CHECK_EQ(input.sink.tables.size(), 1u);

  input.signal(10, first, app::ait_packet, 1, 1, 2);
  input.signal(3, mmt_package_fixture::package_list(3, {}), 0, 1, 0, 2);
  CHECK(!input.sink.routes.back());
  input.signal(4, mmt_package_fixture::package_list(4, {{app::service_package, app::mpt_packet}}),
               0, 1, 0, 2);
  input.mpt(2, mpt, 2);
  CHECK(!input.sink.routes.back()); // the canonical service was retired
  input.attach();
  input.mpt(3, mpt, 2);
  CHECK(input.sink.routes.back());
  input.signal(11, last, app::ait_packet, 1, 3, 2);
  CHECK_EQ(input.sink.tables.size(), 1u);
  input.signal(12, ait, app::ait_packet, 1, 0, 2);
  CHECK_EQ(input.sink.tables.size(), 2u);
}

static void returning_to_a_prior_mpt_packet_requires_a_fresh_receipt(bool foreign_roster) {
  ApplicationInput input;
  const auto advertise = [&](uint8_t version, uint16_t packet) {
    if (foreign_roster) {
      const auto message = mmt_package_fixture::advertised_packages(
          version, {{{0, uint8_t(app::service_package)},
                     mmt_package_fixture::foreign_location(2, 1, packet)}});
      input.signal(version, message, 0, 2, 0, 2);
    } else {
      input.signal(version,
                   mmt_package_fixture::package_list(version, {{app::service_package, packet}}), 0);
    }
  };
  const auto mpt = app::mpt(app::declaration());
  const auto ait = app::ait(app::application_descriptors());
  advertise(1, app::mpt_packet);
  input.mpt(1, mpt);
  const auto service = input.attach();
  input.mpt(2, mpt);
  CHECK(input.sink.routes.back());
  input.signal(1, ait, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);

  advertise(2, app::other_mpt_packet);
  CHECK(!input.sink.routes.back());
  input.mpt(3, mpt); // off-current repeat while the roster advertises a different PID
  CHECK(!input.sink.routes.back());
  advertise(3, app::mpt_packet);
  const auto &restored = input.parser.information()->inventory->services.front();
  CHECK_EQ(restored.id.value, service.value);
  CHECK(restored.mpt_acquired); // inventory can still use its retained MPT
  input.signal(2, ait, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);
  CHECK(!input.sink.routes.back());

  input.mpt(4, mpt); // same wire version is a fresh receipt
  CHECK(input.sink.routes.back());
  input.signal(3, ait, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 2u);
}

static void document_resolution_change_preserves_the_current_ait_source() {
  ApplicationInput input;
  const auto mpt = app::mpt(app::declaration());
  input.mpt(1, mpt);
  input.attach();
  input.mpt(2, mpt);
  CHECK(input.sink.routes.back());
  const auto initial_route = *input.sink.routes.back();
  CHECK_EQ(initial_route.document_resolution, 1);
  const auto ait = app::ait(app::application_descriptors());
  input.signal(1, ait, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);
  const auto route_receipts = input.sink.routes.size();

  auto declaration = app::declaration();
  declaration[4] = 0xef; // reserved document_resolution, reserved low nibble
  input.mpt(3, app::mpt(std::move(declaration), 9));
  CHECK_EQ(input.sink.routes.size(), route_receipts + 1);
  CHECK(input.sink.routes.back());
  CHECK(input.sink.routes.back()->same_ait_source(initial_route));
  CHECK_EQ(input.sink.routes.back()->document_resolution, 0x0e);
  input.signal(2, ait, app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 1u);
}

static void invalid_entry_descriptors_still_deliver_current_control_and_rights() {
  ApplicationInput input;
  const auto mpt = app::mpt(app::declaration());
  input.mpt(1, mpt);
  input.attach();
  input.mpt(2, mpt);
  const auto send = [&](app::Bytes selectors, std::string_view path, uint8_t version) {
    auto descriptors = app::application_descriptor();
    app::append(descriptors, selectors);
    app::descriptor(descriptors, 0x802b, app::bytes(path));
    app::descriptor(descriptors, 0x802c, {1, 0x20, version, 0});
    input.signal(version, app::ait(descriptors, version, 4), app::ait_packet);
    CHECK_EQ(input.sink.tables.size(), version);
    const auto &application = input.sink.tables.back().applications.front();
    CHECK_EQ(application.control_code, 4);
    CHECK_EQ(application.permissions.front().bitmap, 0x2000 | version);
    CHECK(!application.entry(*input.sink.routes.back()));
  };
  const auto valid = app::selector(0x0003, app::http_base);
  send({}, app::http_path, 1);
  send(app::selector(0x0003, app::http_base, 0x43), app::http_path, 2);
  auto duplicated = valid;
  app::append(duplicated, valid);
  send(duplicated, app::http_path, 3);
  auto truncated_base = valid;
  truncated_base[6] = 0xff;
  send(truncated_base, app::http_path, 4);
  auto extensions = valid;
  extensions.back() = 1;
  extensions[2] += 2;
  app::append(extensions, {1, 'x'});
  send(extensions, app::http_path, 5);
  auto duplicate_base = valid;
  duplicate_base[2] += 3;
  app::append(duplicate_base, {1, '/', 0});
  send(duplicate_base, app::http_path, 6);
  send(valid, "https://elsewhere.test/index.html", 7);
  send(valid, "/ui/index.html", 8);
  send(valid, "//elsewhere.test/index.html", 9);
  send(app::selector(0x0003, "https://app.example.test/bs4k"), app::http_path, 10);
  auto bad_permission = app::application_descriptor();
  app::descriptor(bad_permission, 0x802c, {1, 0, 0x20, 1, 4, 'x'});
  input.signal(11, app::ait(bad_permission, 11, 4), app::ait_packet);
  CHECK_EQ(input.sink.tables.size(), 11u);
  CHECK_EQ(input.sink.tables.back().applications.front().permission_state,
           ApplicationPermissionState::invalid);
}

static void bracketed_http_entry_requires_a_valid_ip_literal() {
  ApplicationInput input;
  const auto mpt = app::mpt(app::declaration());
  input.mpt(1, mpt);
  input.attach();
  input.mpt(2, mpt);
  CHECK(input.sink.routes.back());
  const auto send = [&](std::string_view base, uint8_t version,
                        uint8_t control) -> const Application & {
    auto descriptors = app::application_descriptor();
    app::append(descriptors, app::selector(0x0003, base));
    app::descriptor(descriptors, 0x802b, app::bytes(app::http_path));
    app::descriptor(descriptors, 0x802c, {1, 0, 0x20, 0});
    input.signal(version, app::ait(descriptors, version, control), app::ait_packet);
    CHECK_EQ(input.sink.tables.size(), version);
    return input.sink.tables.back().applications.front();
  };

  const auto &invalid = send("https://[not-an-ip-address]/", 1, 4);
  CHECK_EQ(invalid.control_code, 4);
  CHECK_EQ(invalid.permission_state, ApplicationPermissionState::declared);
  CHECK_EQ(invalid.permissions.front().bitmap, 0x0020);
  CHECK(!invalid.entry(*input.sink.routes.back()));

  const auto &ipv6 = send("https://[2001:db8::1]:8443/bs4k/", 2, 1);
  const auto *entry = ipv6.entry(*input.sink.routes.back());
  CHECK(entry);
  CHECK_EQ(std::get<HttpApplicationEntry>(*entry).url,
           "https://[2001:db8::1]:8443/bs4k/ui/index.html?lang=ja&k=%2F");
  const auto &future = send("https://[v1.example]/", 3, 1);
  const auto *future_entry = future.entry(*input.sink.routes.back());
  CHECK(future_entry);
  CHECK_EQ(std::get<HttpApplicationEntry>(*future_entry).url,
           "https://[v1.example]/ui/index.html?lang=ja&k=%2F");
}

int main() {
  try {
    type2_uses_only_the_selected_package_mpt_and_current_mh_ait();
    dt_only_changes_preserve_control_and_reproject_the_entry();
    route_replacement_discards_old_fragment_and_same_flow_package_ambiguity();
    returning_to_a_prior_mpt_packet_requires_a_fresh_receipt(false);
    returning_to_a_prior_mpt_packet_requires_a_fresh_receipt(true);
    document_resolution_change_preserves_the_current_ait_source();
    invalid_entry_descriptors_still_deliver_current_control_and_rights();
    bracketed_http_entry_requires_a_valid_ip_literal();
    repeated_real_diagnostics_are_not_throttled();
    delayed_picture_retains_the_completed_mapping_it_actually_uses();
    sample_range_ends_at_its_last_fragment_before_delayed_emission();
    ordinary_flow_identity_survives_independent_acquisition_order();
    split_input_preserves_owned_samples();
    admission_covers_pending_samples_and_borrowed_subtitle_storage();
    cancel_reset_and_retained_owners_are_independent();
    temporary_shortage_and_partial_eof_do_not_fabricate_samples();
    admission_and_coordinate_failures_are_terminal();
    missing_video_fragment_does_not_stop_audio();
    mpt_replacement_is_package_scoped_and_preserves_old_roots();
    failed_replacement_publishes_no_partial_information();
    oversized_access_unit_is_refused();
    cancellation_stops_cpu_parsing_at_bounded_feed_units();
    information_collection_preserves_budget_for_metadata();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
