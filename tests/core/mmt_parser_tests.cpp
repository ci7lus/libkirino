// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "check.hpp"
#include "mmt/parser.hpp"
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

int main() {
  try {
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
