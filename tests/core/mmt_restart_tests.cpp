// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "demux/demux_internal.hpp"
#include "dvr/packet_store.hpp"
#include "hevc_initialization_fixture.hpp"
#include "input/input_internal.hpp"
#include "kirino/demux.h"
#include "latm_initialization_fixture.hpp"
#include "mmt/duration.hpp"
#include "mmt/index.hpp"
#include "mmt/latm.hpp"
#include "mmt_evidence_fixture.hpp"
#include "mmt_fixture.hpp"
#include "mmt_live_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include "ts_fixture.hpp"
#include <thread>
#include <type_traits>
extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}
#include <iostream>
static_assert(!std::is_copy_constructible_v<kirino::mmt::ResumeProof>);
static_assert(!std::is_move_constructible_v<kirino::mmt::ResumeProof>);
using mmt_live_fixture::valid_wire;

static void primary_alias_is_rejected_before_io() {
  for (unsigned wrappers : {0, 1, 2}) {
    auto wire = mmt_evidence_fixture::compressed(
        1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_fixture::video_discovery_message(1)));
    mmt_fixture::append_video_access_unit(wire, 1);
    fixture::MemorySource memory(wire);
    auto source = memory.source();
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
    KirinoDemuxConfig config{};
    KirinoDemux *demux = nullptr;
    CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    kirino_packet_release(packet);
    KirinoInput *range = input;
    std::array<KirinoInput *, 2> aliases{};
    for (unsigned i = 0; i < wrappers; ++i) {
      auto alias = kirino_input_source(range);
      KirinoInputConfig ic{};
      ic.identity = input->identity;
      CHECK_EQ(kirino_input_create(&alias, &ic, &range), KIRINO_OK);
      aliases[i] = range;
    }
    const auto reads = memory.read_calls, seeks = memory.seek_calls, position = memory.position;
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *proof = nullptr;
    const auto status = kirino_demux_prepare_resume(demux, range, &request, &proof, &report);
    std::cerr << "primary alias wrappers=" << wrappers << " status=" << status
              << " primary seek delta=" << memory.seek_calls - seeks << '\n';
    for (unsigned i = wrappers; i; --i)
      kirino_input_release(aliases[i - 1]);
    kirino_demux_destroy(demux);
    kirino_input_release(input);
    CHECK_EQ(status, KIRINO_INVALID_DATA);
    CHECK_EQ(report.reason, KIRINO_RESUME_ALIAS);
    CHECK(!proof);
    CHECK_EQ(memory.read_calls, reads);
    CHECK_EQ(memory.seek_calls, seeks);
    CHECK_EQ(memory.position, position);
    CHECK(!memory.cancelled);
  }
}

static void chronological_full_header_is_required_before_used_receipts() {
  for (unsigned variant = 0; variant < 8; ++variant) {
    auto wire = valid_wire();
    const size_t full_size = 4 + (size_t(wire[2]) << 8 | wire[3]);
    const std::vector<uint8_t> full(wire.begin(), wire.begin() + full_size);
    uint64_t full_begin = 0;
    if (variant == 1 || variant == 2 || variant == 4) {
      if (variant == 1) {
        wire.erase(wire.begin() + 7, wire.begin() + 49);
        wire[6] = 0x61;
        const size_t extent = full_size - 4 - 42;
        wire[2] = uint8_t(extent >> 8);
        wire[3] = uint8_t(extent);
      }
      size_t last_media = 0;
      for (size_t at = 0; at + 4 <= wire.size();) {
        if (wire[at + 1] != 0xff)
          last_media = at;
        at += 4 + (size_t(wire[at + 2]) << 8 | wire[at + 3]);
      }
      full_begin = last_media;
      for (unsigned i = 0; i < (variant == 4 ? 3u : 1u); ++i)
        wire.insert(wire.begin() + full_begin, full.begin(), full.end());
    } else if (variant == 3) {
      const auto leading = input_test::tlv(0xff, std::vector<uint8_t>(16, 0xff));
      full_begin = leading.size();
      wire.insert(wire.begin(), leading.begin(), leading.end());
    } else if (variant >= 5) {
      std::vector<uint8_t> converted;
      for (size_t at = 0; at + 4 <= wire.size();) {
        const size_t end = at + 4 + (size_t(wire[at + 2]) << 8 | wire[at + 3]);
        if (wire[at + 1] == 3) {
          const size_t payload = at + (wire[at + 6] == 0x60 ? 49 : 7);
          const std::vector<uint8_t> mmtp(wire.begin() + payload, wire.begin() + end);
          input_test::append(
              converted, variant == 5 ? mmt_evidence_fixture::compressed(1, at ? 0x21 : 0x20, mmtp)
                                      : mmt_evidence_fixture::ordinary(variant == 7, mmtp));
        } else
          converted.insert(converted.end(), wire.begin() + at, wire.begin() + end);
        at = end;
      }
      wire = std::move(converted);
    }
    for (unsigned i = 0; i < 16; ++i)
      input_test::pad_tlv(wire);
    fixture::MemorySource primary(wire), independent(wire);
    auto source = primary.source();
    KirinoInputConfig primary_config{};
    primary_config.wait_for_mmt_context = true;
    primary_config.max_probe_bytes = 1024 * 1024;
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, &primary_config, &input), KIRINO_OK);
    KirinoDemuxConfig config{};
    KirinoDemux *demux = nullptr;
    CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    const auto &sample = packet->mmt_sample;
    auto other_source = independent.source();
    KirinoInputConfig ic = primary_config;
    ic.identity = input->identity;
    KirinoInput *other = nullptr;
    CHECK_EQ(kirino_input_create(&other_source, &ic, &other), KIRINO_OK);
    CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
    const auto position = primary.position, reads = primary.read_calls, seeks = primary.seek_calls;
    const auto cursor = input->cursor, prefix_cursor = uint64_t(input->prefix_cursor);
    const auto prefix = input->prefix;
    KirinoTransportCapabilities before{};
    CHECK_EQ(kirino_demux_transport_capabilities(demux, &before), KIRINO_OK);
    CHECK_EQ(before.save.state, KIRINO_CAPABILITY_PENDING);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *proof = nullptr;
    const auto status = kirino_demux_prepare_resume(demux, other, &request, &proof, &report);
    KirinoTransportCapabilities caps{};
    CHECK_EQ(kirino_demux_transport_capabilities(demux, &caps), KIRINO_OK);
    std::cerr << "chronology variant=" << variant << " later_header=" << full_begin
              << " media=" << sample->header.input_range->begin << ".."
              << sample->header.input_range->end
              << " timestamp=" << sample->header.source_timing->timestamp_receipt.range.begin
              << " status=" << status << " reason=" << report.reason << " save=" << caps.save.state;
    if (proof)
      std::cerr << " bootstrap=" << kirino_resume_proof_view(proof)->bootstrap_begin;
    std::cerr << '\n';
    if (variant == 1) {
      CHECK_EQ(status, KIRINO_AGAIN);
      CHECK_EQ(report.reason, KIRINO_RESUME_BOOTSTRAP);
      CHECK(!proof);
      CHECK_EQ(caps.save.state, KIRINO_CAPABILITY_PENDING);
      CHECK_EQ(sample->header.input_range->end, full_begin);
      CHECK_EQ(sample->header.source_timing->timestamp_receipt.range.begin, 0u);
    } else {
      CHECK_EQ(status, KIRINO_OK);
      CHECK(proof);
      CHECK_EQ(report.reason, KIRINO_RESUME_ACQUIRED);
      CHECK_EQ(caps.save.state, KIRINO_CAPABILITY_AVAILABLE);
      CHECK_EQ(kirino_resume_proof_view(proof)->bootstrap_begin, variant == 3 ? 20u : 0u);
    }
    CHECK_EQ(caps.decode.state, before.decode.state);
    CHECK_EQ(caps.display.state, before.display.state);
    CHECK_EQ(primary.position, position);
    CHECK_EQ(primary.read_calls, reads);
    CHECK_EQ(primary.seek_calls, seeks);
    CHECK_EQ(input->cursor, cursor);
    CHECK_EQ(input->prefix_cursor, prefix_cursor);
    CHECK_EQ(input->prefix, prefix);
    CHECK(!primary.cancelled);
    kirino_resume_proof_release(proof);
    kirino_input_release(other);
    kirino_packet_release(packet);
    kirino_demux_destroy(demux);
    kirino_input_release(input);
    CHECK_EQ(primary.references, 1);
    CHECK_EQ(independent.references, 1);
  }
}

static void repeated_actual_receipt_keeps_semantics_and_rebased_presentation_is_bound() {
  using namespace kirino::mmt;
  const auto first_wire = valid_wire();
  KirinoSourceIdentity *id = nullptr;
  CHECK_EQ(kirino_source_identity_create(&id), KIRINO_OK);
  {
    Budget budget;
    Parser parser({id->id, 1}, id->catalog, 1, budget);
    CHECK_EQ(parser.feed(first_wire, 0), KIRINO_OK);
    const auto information = parser.information();
    const auto service = information->inventory->services.front().id;
    const auto receipt = parser.restart_receipt(service);
    CHECK(receipt);
    auto repeated = mmt_evidence_fixture::compressed(
        1, 0x60, mmt_fixture::signalling_mmtp(2, 0, mmt_fixture::video_discovery_message(1)));
    CHECK_EQ(parser.feed(repeated, first_wire.size()), KIRINO_OK);
    const auto latest = parser.restart_receipt(service);
    CHECK(latest);
    CHECK_EQ(latest->header_begin, first_wire.size());
    CHECK(latest->mpt_range != receipt->mpt_range);
    CHECK_EQ(parser.information()->inventory, information->inventory);
    CHECK_EQ(parser.information()->mpt_evidence[0], information->mpt_evidence[0]);
  }
  kirino_source_identity_release(id);
  std::vector<uint8_t> wire;
  for (uint32_t mpu = 1; mpu <= 3; ++mpu) {
    auto part = valid_wire(mpu, uint64_t(99 + mpu) << 32, 1 + (mpu - 1) * 5, mpu == 3);
    CHECK(part.size() < 1020);
    input_test::append(part,
                       input_test::tlv(0xff, std::vector<uint8_t>(1024 - part.size() - 4, 0xff)));
    wire.insert(wire.end(), part.begin(), part.end());
  }
  fixture::MemorySource primary(wire), independent(wire);
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
  KirinoTrackID track{};
  KirinoTime target{};
  for (unsigned i = 0; i < 3; ++i) {
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    std::cerr << "binding sample=" << i << " pts=" << packet->view.pts.value
              << " epoch=" << packet->view.epoch << '\n';
    if (i == 1) {
      track = packet->view.track;
      target = packet->view.pts;
    }
    kirino_packet_release(packet);
  }
  auto range_source = independent.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  KirinoResumeRequest request{};
  request.track = track;
  request.target = target;
  KirinoResumeReport report{};
  KirinoResumeProof *proof = nullptr;
  const auto status = kirino_demux_prepare_resume(demux, other, &request, &proof, &report);
  std::cerr << "binding resume=" << status << " reason=" << report.reason
            << " begin=" << report.raw_begin << " witnesses=" << report.compared_witnesses << '\n';
  CHECK_EQ(status, KIRINO_OK);
  const auto &view = *kirino_resume_proof_view(proof);
  CHECK_EQ(view.raw_begin, 1024u);
  CHECK_EQ(view.original_pts.value, 180000);
  CHECK_EQ(view.original_pts.timescale, 180000);
  CHECK_EQ(view.replay_pts.value, 0);
  CHECK_EQ(view.source_ntp, uint64_t(101) << 32);
  CHECK_EQ(view.witness_count, 2u);
  kirino_resume_proof_release(proof);
  kirino_input_release(other);
  kirino_demux_destroy(demux);
  kirino_input_release(input);
}

static void independent_io_certifies_owned_raw_and_preserves_primary() {
  auto wire = valid_wire();
  fixture::MemorySource memory(wire), independent(wire);
  auto source = memory.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
  KirinoPacket *packet = nullptr;
  const auto next = kirino_demux_next(demux, &packet);
  std::cerr << "first packet status=" << next << '\n';
  CHECK_EQ(next, KIRINO_OK);
  CHECK(packet->mmt_sample->header.source_timing->ordinal_qualified);
  KirinoTransportCapabilities before{};
  CHECK_EQ(kirino_demux_transport_capabilities(demux, &before), KIRINO_OK);
  CHECK_EQ(before.save.state, KIRINO_CAPABILITY_PENDING);
  auto other_source = independent.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&other_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  const auto reads = memory.read_calls, seeks = memory.seek_calls, position = memory.position;
  const auto cursor = input->cursor;
  const auto prefix_cursor = input->prefix_cursor;
  const auto prefix = input->prefix;
  KirinoResumeRequest request{};
  KirinoResumeReport report{};
  KirinoResumeProof *proof = nullptr;
  const auto result = kirino_demux_prepare_resume(demux, other, &request, &proof, &report);
  std::cerr << "resume status=" << result << " reason=" << report.reason
            << " index=" << report.index_entries << " read=" << report.read_bytes
            << " compared=" << report.compared_witnesses << '\n';
  CHECK_EQ(result, KIRINO_OK);
  CHECK(proof);
  CHECK_EQ(report.reason, KIRINO_RESUME_ACQUIRED);
  CHECK_GT(independent.seek_calls, 0u);
  CHECK_GT(report.read_bytes, 0u);
  CHECK_GT(report.compared_witnesses, 0u);
  CHECK_EQ(memory.read_calls, reads);
  CHECK_EQ(memory.seek_calls, seeks);
  CHECK_EQ(memory.position, position);
  CHECK_EQ(input->cursor, cursor);
  CHECK_EQ(input->prefix_cursor, prefix_cursor);
  CHECK_EQ(input->prefix, prefix);
  CHECK(!memory.cancelled);
  KirinoTransportCapabilities after{};
  CHECK_EQ(kirino_demux_transport_capabilities(demux, &after), KIRINO_OK);
  CHECK_EQ(after.save.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(after.decode.state, before.decode.state);
  CHECK_EQ(after.display.state, before.display.state);
  const auto view = *kirino_resume_proof_view(proof);
  CHECK_GT(view.raw_end, view.media_end);
  CHECK_EQ(view.source_ntp, packet->mmt_sample->header.source_timing->ntp);
  kirino_packet_release(packet);
  kirino_demux_destroy(demux);
  kirino_input_release(input);
  independent.bytes.assign(independent.bytes.size(), 0);
  kirino_input_release(other);
  std::vector<uint8_t> raw(size_t(view.raw_end));
  size_t copied = 0;
  CHECK_EQ(kirino_resume_proof_copy(proof, 0, raw.data(), raw.size(), &copied), KIRINO_OK);
  CHECK_EQ(copied, raw.size());
  CHECK(std::equal(raw.begin(), raw.end(), wire.begin()));
  kirino_resume_proof_release(proof);
  CHECK_EQ(memory.references, 1);
  CHECK_EQ(independent.references, 1);
}

static void refusals_preserve_primary_and_previous_proof() {
  for (unsigned control = 0; control < 12; ++control) {
    const auto wire = valid_wire();
    fixture::MemorySource memory(wire), independent(wire);
    auto source = memory.source();
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
    KirinoDemuxConfig config{};
    KirinoDemux *demux = nullptr;
    CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    kirino_packet_release(packet);
    auto range_source = independent.source();
    KirinoInputConfig ic{};
    ic.identity = input->identity;
    KirinoInput *other = nullptr;
    CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
    CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *old = nullptr;
    CHECK_EQ(kirino_demux_prepare_resume(demux, other, &request, &old, &report), KIRINO_OK);
    const auto saved = *kirino_resume_proof_view(old);
    kirino_input_release(other);
    other = nullptr;
    independent.position = 0;
    if (control == 0)
      range_source = memory.source();
    if (control == 1)
      ic.identity = nullptr;
    if (control == 2)
      independent.bytes[300] ^= 1;
    if (control == 3) {
      range_source.read = [](void *c, uint8_t *out, size_t capacity) {
        auto &s = *static_cast<fixture::MemorySource *>(c);
        auto result = s.source().read(c, out, capacity);
        if (!s.finite)
          ++result.physical_offset;
        return result;
      };
    }
    if (control == 11) {
      range_source.read = [](void *c, uint8_t *out, size_t capacity) {
        return static_cast<fixture::MemorySource *>(c)->source().read(
            c, out, std::min<size_t>(31, capacity));
      };
      request.max_reads = 1;
    }
    CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
    if (control != 0)
      CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
    if (control == 3)
      independent.finite = false;
    if (control == 4)
      request.max_read_bytes = 1;
    if (control == 5)
      request.max_parse_bytes = 1;
    if (control == 6)
      request.max_raw_bytes = 1;
    if (control == 7)
      request.max_metadata_bytes = 1;
    if (control == 8)
      kirino_input_cancel(other);
    if (control == 9) {
      kirino_input_release(other);
      independent.position = 0;
      range_source.read = [](void *c, uint8_t *out, size_t capacity) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return static_cast<fixture::MemorySource *>(c)->source().read(c, out, capacity);
      };
      CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
      CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
      request.max_milliseconds = 1;
    }
    if (control == 10)
      std::fill(independent.bytes.begin(), independent.bytes.begin() + 100, 0);
    const auto reads = memory.read_calls, seeks = memory.seek_calls, position = memory.position;
    const auto cursor = input->cursor;
    const auto prefix_cursor = input->prefix_cursor;
    const auto prefix = input->prefix;
    KirinoResumeProof *failed = nullptr;
    const auto status = kirino_demux_prepare_resume(demux, other, &request, &failed, &report);
    std::cerr << "refusal control=" << control << " status=" << status
              << " reason=" << report.reason << '\n';
    CHECK(status != KIRINO_OK);
    CHECK(!failed);
    CHECK_EQ(memory.read_calls, reads);
    CHECK_EQ(memory.seek_calls, seeks);
    CHECK_EQ(memory.position, position);
    CHECK_EQ(input->cursor, cursor);
    CHECK_EQ(input->prefix_cursor, prefix_cursor);
    CHECK_EQ(input->prefix, prefix);
    CHECK(!memory.cancelled);
    if (control == 0 || control == 1)
      CHECK_EQ(report.reads, 0u);
    if (control == 11) {
      CHECK_EQ(report.reads, 1u);
      CHECK_EQ(report.reason, KIRINO_RESUME_LIMIT);
    }
    KirinoTransportCapabilities capabilities{};
    CHECK_EQ(kirino_demux_transport_capabilities(demux, &capabilities), KIRINO_OK);
    CHECK_EQ(capabilities.save.state, KIRINO_CAPABILITY_AVAILABLE);
    CHECK_EQ(kirino_resume_proof_view(old)->raw_end, saved.raw_end);
    kirino_resume_proof_release(old);
    kirino_input_release(other);
    kirino_demux_destroy(demux);
    kirino_input_release(input);
  }
}

static void retained_old_and_new_proofs_share_the_actual_parent() {
  auto wire = valid_wire();
  fixture::MemorySource primary(wire), independent(wire);
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  auto range_source = independent.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  kirino::mmt::Limits limits;
  limits.raw.objects = 2;
  kirino::mmt::Budget budget(limits);
  {
    kirino::demux::MMTDemux backend(*input, {}, budget);
    CHECK_EQ(backend.initialize(), KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(backend.next(&packet), KIRINO_OK);
    kirino_packet_release(packet);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *old = nullptr, *current = nullptr, *candidate = nullptr;
    CHECK_EQ(backend.prepare_resume(*other, request, &old, report), KIRINO_OK);
    CHECK_EQ(backend.prepare_resume(*other, request, &current, report), KIRINO_OK);
    const auto usage = budget.usage(kirino::mmt::StorageKind::raw);
    CHECK_EQ(usage.objects, 2u);
    CHECK_EQ(backend.prepare_resume(*other, request, &candidate, report), KIRINO_LIMIT);
    CHECK(!candidate);
    CHECK_EQ(budget.usage(kirino::mmt::StorageKind::raw).bytes, usage.bytes);
    CHECK_EQ(backend.transport_capabilities().save.state, KIRINO_CAPABILITY_AVAILABLE);
    kirino_resume_proof_release(old);
    CHECK_EQ(backend.prepare_resume(*other, request, &candidate, report), KIRINO_OK);
    CHECK_EQ(budget.usage(kirino::mmt::StorageKind::raw).objects, 2u);
    kirino_resume_proof_release(current);
    kirino_resume_proof_release(candidate);
  }
  kirino_input_release(other);
  kirino_input_release(input);
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void physical_again_retries_obey_the_operation_read_cap() {
  static size_t again = 0, attempts = 0;
  static KirinoInput *cancel_on_read = nullptr;
  for (unsigned wrappers : {0, 2})
    for (unsigned control : {0, 1, 2}) {
      auto wire = valid_wire();
      fixture::MemorySource primary(wire), independent(wire);
      auto source = primary.source();
      KirinoInput *input = nullptr;
      CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
      KirinoDemuxConfig config{};
      KirinoDemux *demux = nullptr;
      CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
      KirinoPacket *packet = nullptr;
      CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
      kirino_packet_release(packet);
      auto range_source = independent.source();
      range_source.read = [](void *c, uint8_t *out, size_t capacity) {
        ++attempts;
        if (cancel_on_read) {
          auto *input = cancel_on_read;
          cancel_on_read = nullptr;
          kirino_input_cancel(input);
        }
        if (again) {
          --again;
          return KirinoReadResult{KIRINO_AGAIN, 0,
                                  static_cast<fixture::MemorySource *>(c)->position};
        }
        return static_cast<fixture::MemorySource *>(c)->source().read(c, out, capacity);
      };
      KirinoInputConfig ic{};
      ic.identity = input->identity;
      KirinoInput *range = nullptr;
      std::array<KirinoInput *, 3> owners{};
      again = 0;
      CHECK_EQ(kirino_input_create(&range_source, &ic, &range), KIRINO_OK);
      owners[0] = range;
      CHECK_EQ(kirino_input_probe(range), KIRINO_OK);
      for (unsigned i = 1; i <= wrappers; ++i) {
        auto wrapper = kirino_input_source(range);
        CHECK_EQ(kirino_input_create(&wrapper, &ic, &range), KIRINO_OK);
        owners[i] = range;
        CHECK_EQ(kirino_input_probe(range), KIRINO_OK);
      }
      KirinoResumeRequest request{};
      KirinoResumeReport report{};
      KirinoResumeProof *old = nullptr, *proof = nullptr;
      CHECK_EQ(kirino_demux_prepare_resume(demux, range, &request, &old, &report), KIRINO_OK);
      const auto reads = primary.read_calls, seeks = primary.seek_calls,
                 position = primary.position;
      const auto cursor = input->cursor, prefix_cursor = uint64_t(input->prefix_cursor);
      const auto prefix = input->prefix;
      again = control == 2 ? 1000 : 3;
      attempts = 0;
      if (!control)
        request.max_reads = 1;
      if (control == 1)
        cancel_on_read = range;
      if (control == 2)
        request.max_milliseconds = 30;
      const auto status = kirino_demux_prepare_resume(demux, range, &request, &proof, &report);
      std::cerr << "physical AGAIN wrappers=" << wrappers << " control=" << control
                << " status=" << status << " report reads=" << report.reads
                << " physical attempts=" << attempts << '\n';
      CHECK_EQ(status, control == 1 ? KIRINO_CANCELLED : KIRINO_LIMIT);
      CHECK_EQ(report.reason, control == 1   ? KIRINO_RESUME_CANCELLED
                              : control == 2 ? KIRINO_RESUME_DEADLINE
                                             : KIRINO_RESUME_LIMIT);
      CHECK(!proof);
      CHECK_EQ(report.reads, attempts);
      CHECK_EQ(owners[0]->reader.status(), status);
      CHECK_EQ(range->reader.status(), status);
      if (control == 2) {
        CHECK_GT(attempts, 1u);
        CHECK(attempts < 256);
        CHECK_EQ(owners[0]->reader.limit_reason(), kirino::ReadLimit::deadline);
      } else {
        CHECK_EQ(report.reads, 1u);
        CHECK_EQ(attempts, 1u);
      }
      if (control == 1) {
        attempts = 0;
        CHECK_EQ(kirino_demux_prepare_resume(demux, range, &request, &proof, &report),
                 KIRINO_CANCELLED);
        CHECK_EQ(attempts, 0u);
        CHECK_EQ(report.reads, 0u);
        CHECK(!proof);
      }
      CHECK_EQ(primary.read_calls, reads);
      CHECK_EQ(primary.seek_calls, seeks);
      CHECK_EQ(primary.position, position);
      CHECK_EQ(input->cursor, cursor);
      CHECK_EQ(input->prefix_cursor, prefix_cursor);
      CHECK_EQ(input->prefix, prefix);
      CHECK(!primary.cancelled);
      KirinoTransportCapabilities capabilities{};
      CHECK_EQ(kirino_demux_transport_capabilities(demux, &capabilities), KIRINO_OK);
      CHECK_EQ(capabilities.save.state, KIRINO_CAPABILITY_AVAILABLE);
      CHECK(kirino_resume_proof_view(old));
      kirino_resume_proof_release(old);
      kirino_demux_destroy(demux);
      kirino_input_release(input);
      for (unsigned i = wrappers + 1; i; --i)
        kirino_input_release(owners[i - 1]);
      CHECK_EQ(independent.references, 1);
      if (control)
        CHECK(independent.cancelled);
    }
}

static void externally_released_old_metadata_does_not_corrupt_operation_admission() {
  static KirinoResumeProof *release_on_read = nullptr;
  auto wire = valid_wire();
  fixture::MemorySource primary(wire), independent(wire);
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  auto range_source = independent.source();
  range_source.read = [](void *c, uint8_t *out, size_t capacity) {
    if (release_on_read) {
      auto *old = release_on_read;
      release_on_read = nullptr;
      kirino_resume_proof_release(old);
    }
    return static_cast<fixture::MemorySource *>(c)->source().read(c, out, capacity);
  };
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  kirino::mmt::Budget budget;
  {
    kirino::demux::MMTDemux backend(*input, {}, budget);
    CHECK_EQ(backend.initialize(), KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(backend.next(&packet), KIRINO_OK);
    kirino_packet_release(packet);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *old = nullptr, *current = nullptr, *candidate = nullptr;
    CHECK_EQ(backend.prepare_resume(*other, request, &old, report), KIRINO_OK);
    CHECK_EQ(backend.prepare_resume(*other, request, &current, report), KIRINO_OK);
    release_on_read = old;
    request.max_witnesses = 1;
    CHECK_EQ(backend.prepare_resume(*other, request, &candidate, report), KIRINO_OK);
    CHECK(!release_on_read);
    kirino_resume_proof_release(current);
    kirino_resume_proof_release(candidate);
  }
  kirino_input_release(other);
  kirino_input_release(input);
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void current_proof_expires_on_actual_configuration_change() {
  auto wire = valid_wire();
  for (unsigned i = 0; i < 512; ++i)
    input_test::pad_tlv(wire);
  auto update = mmt_fixture::video_discovery_message(1);
  const std::array<uint8_t, 5> descriptor{0x80, 0x11, 2, 0, 0};
  const auto at = std::search(update.begin(), update.end(), descriptor.begin(), descriptor.end());
  CHECK(at != update.end());
  at[4] = 1;
  auto signal = mmt_fixture::tlv_for_mmtp(1, mmt_fixture::signalling_mmtp(2, 0, update));
  wire.insert(wire.end(), signal.begin(), signal.end());
  fixture::MemorySource primary(wire), independent(wire);
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
  kirino_packet_release(packet);
  auto range_source = independent.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  KirinoResumeRequest request{};
  KirinoResumeReport report{};
  KirinoResumeProof *proof = nullptr;
  CHECK_EQ(kirino_demux_prepare_resume(demux, other, &request, &proof, &report), KIRINO_OK);
  const auto historical = *kirino_resume_proof_view(proof);
  KirinoTransportCapabilities capability{};
  CHECK_EQ(kirino_demux_transport_capabilities(demux, &capability), KIRINO_OK);
  CHECK_EQ(capability.save.state, KIRINO_CAPABILITY_AVAILABLE);
  CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_END);
  CHECK_EQ(kirino_demux_transport_capabilities(demux, &capability), KIRINO_OK);
  CHECK_EQ(capability.save.state, KIRINO_CAPABILITY_PENDING);
  CHECK_EQ(kirino_resume_proof_view(proof)->configuration_revision,
           historical.configuration_revision);
  kirino_input_release(other);
  kirino_demux_destroy(demux);
  kirino_input_release(input);
  kirino_resume_proof_release(proof);
}

static void actual_missing_parameter_and_selected_subtitle_closure_refuse() {
  for (bool subtitle : {false, true}) {
    auto wire = valid_wire();
    if (subtitle) {
      const auto header_size = 4 + (size_t(wire[2]) << 8 | wire[3]);
      auto all = mmt_evidence_fixture::compressed(
          1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_fixture::discovery_message()));
      all.insert(all.end(), wire.begin() + header_size, wire.end());
      wire = std::move(all);
      auto audio = latm_fixture::loas(2);
      audio.erase(audio.begin(), audio.begin() + 3);
      auto media = mmt_fixture::tlv_for_mmtp(
          1, mmt_fixture::mmtp_packet(0xf310, 1, 100U << 16, true,
                                      mmt_fixture::mpu_payload(1, audio)));
      wire.insert(wire.end(), media.begin(), media.end());
    } else {
      bool changed = false;
      for (size_t begin = 0; begin + 4 < wire.size();) {
        const auto size = 4 + (size_t(wire[begin + 2]) << 8 | wire[begin + 3]);
        constexpr size_t nal = 4 + 3 + 12 + 22 + 4;
        if (size > nal && wire[begin + 9] == 0xf3 && wire[begin + 10] == 0 &&
            (wire[begin + nal] >> 1 & 63) == 32) {
          wire[begin + nal] = 39 << 1;
          changed = true;
          break;
        }
        begin += size;
      }
      CHECK(changed);
    }
    fixture::MemorySource primary(wire), independent(wire);
    auto source = primary.source();
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
    KirinoDemuxConfig config{};
    KirinoDemux *demux = nullptr;
    CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    kirino_packet_release(packet);
    if (subtitle) {
      CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
      kirino_packet_release(packet);
    }
    auto range_source = independent.source();
    KirinoInputConfig ic{};
    ic.identity = input->identity;
    KirinoInput *other = nullptr;
    CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
    CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *proof = nullptr;
    const auto status = kirino_demux_prepare_resume(demux, other, &request, &proof, &report);
    std::cerr << "missing closure subtitle=" << subtitle << " status=" << status
              << " reason=" << report.reason << '\n';
    CHECK(status != KIRINO_OK);
    CHECK(!proof);
    CHECK_EQ(report.reason, subtitle ? KIRINO_RESUME_SUBTITLE_STATE : KIRINO_RESUME_INITIALIZATION);
    KirinoTransportCapabilities capabilities{};
    CHECK_EQ(kirino_demux_transport_capabilities(demux, &capabilities), KIRINO_OK);
    CHECK_EQ(capabilities.save.state, KIRINO_CAPABILITY_PENDING);
    kirino_input_release(other);
    kirino_demux_destroy(demux);
    kirino_input_release(input);
  }
}

static void exact_duration_evidence_does_not_invent_a_terminal_video_frame() {
  using namespace kirino::mmt;
  std::array<Witness, 3> w{};
  std::array<KirinoTime, 3> duration{};
  for (size_t i = 0; i < w.size(); ++i) {
    auto &h = w[i].header;
    h.epoch = 1;
    h.observation = {{1}, 1};
    h.source_timing = SourceTiming{};
    h.source_timing->ntp = (uint64_t(100) << 32) | 1;
    h.source_timing->timescale = 60000;
    h.source_timing->pts_offset = int64_t(i) * 1001;
  }
  auto evidence = observed_duration(w, duration);
  CHECK_EQ(evidence.state, KIRINO_RESUME_DURATION_PROVISIONAL);
  CHECK_EQ(evidence.observed_hull.value, 1001);
  CHECK_EQ(evidence.observed_hull.timescale, 30000);
  std::swap(w[0], w[2]);
  CHECK_EQ(observed_duration(w, duration).observed_hull.value, 1001);
  w[1].header.source_timing.reset();
  CHECK_EQ(observed_duration(w, duration).state, KIRINO_RESUME_DURATION_UNKNOWN);
  w[1] = w[0];
  w[1].header.epoch = 2;
  CHECK_EQ(observed_duration(w, duration).state, KIRINO_RESUME_DURATION_UNKNOWN);
  w[1] = w[0];
  w[1].header.discontinuity = true;
  CHECK_EQ(observed_duration(w, duration).state, KIRINO_RESUME_DURATION_UNKNOWN);
  std::array<Witness, 1> audio{w[0]};
  std::array<KirinoTime, 1> terminal{{{1024, 48000, 1, true}}};
  evidence = observed_duration(audio, terminal);
  CHECK_EQ(evidence.state, KIRINO_RESUME_DURATION_PROVISIONAL);
  CHECK_EQ(evidence.observed_hull.value, 8);
  CHECK_EQ(evidence.observed_hull.timescale, 375);
  terminal[0] = {};
  CHECK_EQ(observed_duration(audio, terminal).state, KIRINO_RESUME_DURATION_UNKNOWN);
}

static void duration_preserves_cancellation_and_rejects_wide_overflow() {
  using namespace kirino::mmt;
  std::array<Witness, 2> witnesses{};
  std::array<KirinoTime, 2> terminal{};
  auto &first = witnesses[0].header.source_timing.emplace();
  auto &last = witnesses[1].header.source_timing.emplace();
  first.timescale = last.timescale = UINT32_MAX;

  // The NTP anchor advances 2^30 seconds. The tick offset cancels all but one.
  last.ntp = uint64_t{1} << 62;
  last.pts_offset = -((int64_t{1} << 30) - 1) * last.timescale;
  const auto duration = observed_duration(witnesses, terminal);
  CHECK_EQ(duration.state, KIRINO_RESUME_DURATION_PROVISIONAL);
  CHECK_EQ(duration.observed_hull.value, 1);
  CHECK_EQ(duration.observed_hull.timescale, 1);
  terminal.back() = {INT64_MAX, 1, 0, true};
  CHECK_EQ(observed_duration(witnesses, terminal).state, KIRINO_RESUME_DURATION_UNKNOWN);

  terminal.back() = {};
  last.ntp = 0;
  first.pts_offset = INT64_MIN;
  last.pts_offset = INT64_MAX;
  CHECK_EQ(observed_duration(witnesses, terminal).state, KIRINO_RESUME_DURATION_UNKNOWN);
}

static void presentation_binding_rejects_local_dts_change_with_unchanged_source_facts() {
  using namespace kirino::mmt;
  Sample::Header origin{};
  origin.epoch = 4;
  origin.pts = {6006, 60000, 4, true};
  origin.dts = {4004, 60000, 4, true};
  origin.source_timing = SourceTiming{};
  origin.source_timing->ntp = uint64_t(100) << 32;
  origin.source_timing->pts_offset = 6006;
  origin.source_timing->dts_offset = 4004;
  origin.source_timing->timescale = 60000;
  auto fresh = origin;
  fresh.epoch = 1;
  fresh.pts = {0, 60000, 1, true};
  fresh.dts = {-2002, 60000, 1, true};
  CHECK(matches_presentation_binding(origin, fresh, origin, fresh));
  auto later = origin;
  later.pts.value = later.dts.value = 5005;
  later.source_timing->pts_offset = later.source_timing->dts_offset = 5005;
  auto replay = later;
  replay.epoch = 1;
  replay.pts = replay.dts = {-1001, 60000, 1, true};
  CHECK(matches_presentation_binding(origin, fresh, later, replay));
  auto damaged = fresh;
  ++damaged.dts.value;
  CHECK_EQ(damaged.source_timing, origin.source_timing);
  const auto accepted = matches_presentation_binding(origin, damaged, origin, damaged);
  std::cerr << "changed local RAP DTS accepted=" << accepted
            << " unchanged source receipts=" << (damaged.source_timing == origin.source_timing)
            << '\n';
  CHECK(!accepted);
  damaged = replay;
  ++damaged.dts.value;
  CHECK_EQ(damaged.source_timing, later.source_timing);
  CHECK(!matches_presentation_binding(origin, fresh, later, damaged));
}

static void selected_audio_and_video_are_both_replayed_before_save_promotion() {
  std::vector<uint8_t> video_descriptors, audio_descriptors;
  mmt_fixture::descriptor(video_descriptors, 0x8011, {0, 0});
  mmt_fixture::descriptor(audio_descriptors, 0x8011, {1, 0x10});
  mmt_fixture::descriptor(audio_descriptors, 0x8014,
                          {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  mmt_fixture::timing_descriptors(video_descriptors, 1, 180000);
  mmt_fixture::timing_descriptors(audio_descriptors, 1, 48000);
  std::vector<uint8_t> body{0xfc, 2, 0, 101, 0, 0, 2};
  mmt_fixture::asset(body, 0xf300, "hev1", video_descriptors);
  mmt_fixture::asset(body, 0xf310, "mp4a", audio_descriptors);
  std::vector<uint8_t> table{0x20, 8};
  mmt_fixture::append_u16(table, uint16_t(body.size()));
  table.insert(table.end(), body.begin(), body.end());
  auto wire = mmt_evidence_fixture::compressed(
      1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::pa(table)));
  auto video = valid_wire();
  const auto header_size = 4 + (size_t(video[2]) << 8 | video[3]);
  wire.insert(wire.end(), video.begin() + header_size, video.end());
  auto audio = latm_fixture::loas(13);
  audio.erase(audio.begin(), audio.begin() + 3);
  const auto media = mmt_fixture::tlv_for_mmtp(
      1, mmt_fixture::mmtp_packet(0xf310, 1, 100U << 16, true, mmt_fixture::mpu_payload(1, audio)));
  wire.insert(wire.end(), media.begin(), media.end());
  fixture::MemorySource primary(wire), independent(wire);
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
  for (unsigned i = 0; i < 2; ++i) {
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    kirino_packet_release(packet);
  }
  auto range_source = independent.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  KirinoResumeRequest request{};
  KirinoResumeReport report{};
  KirinoResumeProof *proof = nullptr;
  CHECK_EQ(kirino_demux_prepare_resume(demux, other, &request, &proof, &report), KIRINO_OK);
  CHECK_EQ(report.compared_witnesses, 2u);
  CHECK_EQ(kirino_resume_proof_view(proof)->witness_count, 2u);
  CHECK(kirino_resume_proof_view(proof)->selected_component_coverage);
  CHECK_EQ(kirino_resume_proof_view(proof)->access_unit_duration.value, 1024);
  CHECK_EQ(kirino_resume_proof_view(proof)->access_unit_duration.timescale, 48000);
  CHECK(kirino_resume_proof_view(proof)->duration_state != KIRINO_RESUME_DURATION_COMPLETE);
  kirino_resume_proof_release(proof);
  kirino_input_release(other);
  kirino_demux_destroy(demux);
  kirino_input_release(input);
}

static void supplementary_declaration_refusal_does_not_change_replay_receipts() {
  using namespace kirino;
  const auto wire = valid_wire();
  fixture::MemorySource independent(wire);
  auto source = independent.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  mmt::Budget budget;
  {
    KirinoObservationID observation{};
    CHECK_EQ(next_acquisition(*input->identity, observation), KIRINO_OK);
    mmt::Parser parser(observation, input->identity->catalog, observation.acquisition_epoch, budget,
                       mmt::Collection::playback, selection::Automatic{});
    auto pressure =
        budget.reserve(mmt::StorageKind::index, budget.available_bytes(mmt::StorageKind::index));
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
    std::shared_ptr<const mmt::Sample> sample;
    CHECK_EQ(parser.next(sample), KIRINO_OK);
    CHECK(sample->header.source_timing->declaration_limited);
    CHECK(!sample->header.source_timing->declaration);
    pressure.reset();
    mmt::Index index(budget);
    index.source_head(true);
    index.observe_raw(wire, 0, parser);
    index.observe(*sample, parser);
    CHECK_EQ(index.size(), 1u);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    std::shared_ptr<const mmt::ResumeProof> proof;
    const auto status = index.resolve(request, *input, *input->identity, parser, proof, report);
    std::cerr << "supplementary replay status=" << status << " reason=" << report.reason
              << " witnesses=" << report.compared_witnesses << "\n";
    CHECK_EQ(status, KIRINO_OK);
    CHECK(proof);
    CHECK_EQ(report.reason, KIRINO_RESUME_ACQUIRED);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
  kirino_input_release(input);
}

static void sparse_index_deduplicates_and_keeps_endpoints_under_pressure() {
  kirino::mmt::Limits limits;
  limits.index.bytes = 20 * 1024;
  limits.index.objects = 16;
  kirino::mmt::Budget budget(limits);
  KirinoSourceIdentity *identity = nullptr;
  CHECK_EQ(kirino_source_identity_create(&identity), KIRINO_OK);
  {
    kirino::mmt::Parser parser({identity->id, 1}, identity->catalog, 1, budget);
    const auto wire = valid_wire();
    CHECK_EQ(parser.feed(wire, 0), KIRINO_OK);
    std::shared_ptr<const kirino::mmt::Sample> original;
    CHECK_EQ(parser.next(original), KIRINO_OK);
    kirino::mmt::Index index(budget);
    index.source_head(true);
    index.observe(*original, parser);
    const auto first = index.entries().front().header.input_range;
    const auto held_bytes = budget.usage(kirino::mmt::StorageKind::index).bytes;
    for (unsigned i = 0; i < 10; ++i)
      index.observe(*original, parser);
    CHECK_EQ(index.size(), 1u);
    CHECK_EQ(budget.usage(kirino::mmt::StorageKind::index).bytes, held_bytes);
    for (uint64_t i = 1; i < 100; ++i) {
      auto h = original->header;
      h.decode_order = i;
      h.input_range = kirino::mmt::Range{first->begin + i * 1024, first->end + i * 1024};
      h.parse_dependency_end = *h.parse_dependency_end + i * 1024;
      std::shared_ptr<const kirino::mmt::Sample> sample;
      CHECK_EQ(kirino::mmt::Sample::copy(h, original->configuration, {original->payload, {}},
                                         budget, sample),
               KIRINO_OK);
      index.observe(*sample, parser);
    }
    CHECK(!index.complete());
    CHECK_GT(index.bucket(), 1u);
    CHECK(index.size() <= limits.index.objects);
    CHECK_EQ(index.entries().front().header.input_range, first);
    CHECK_EQ(index.entries().back().header.decode_order, 99u);
    CHECK(budget.usage(kirino::mmt::StorageKind::index).bytes <= limits.index.bytes);
  }
  kirino_source_identity_release(identity);
  CHECK_EQ(budget.usage().bytes, 0u);
}

static void suffix_from_an_actual_bootstrap_is_replayed_at_physical_offsets() {
  const auto prefix = valid_wire();
  auto wire = prefix;
  const auto suffix = valid_wire();
  wire.insert(wire.end(), suffix.begin(), suffix.end());
  fixture::OffsetSource primary(suffix, prefix.size()), independent(suffix, prefix.size());
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
  CHECK(packet->mmt_sample->header.source_timing->ordinal_qualified);
  auto range_source = independent.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  KirinoResumeRequest request{};
  KirinoResumeReport report{};
  KirinoResumeProof *proof = nullptr;
  const auto status = kirino_demux_prepare_resume(demux, other, &request, &proof, &report);
  std::cerr << "suffix status=" << status << " reason=" << report.reason
            << " begin=" << report.raw_begin << '\n';
  CHECK_EQ(status, KIRINO_OK);
  CHECK_EQ(report.raw_begin, prefix.size());
  CHECK_GT(report.raw_end, report.raw_begin);
  CHECK(!kirino_resume_proof_view(proof)->head_coverage);
  kirino_resume_proof_release(proof);
  kirino_input_release(other);
  kirino_packet_release(packet);
  kirino_demux_destroy(demux);
  kirino_input_release(input);
}

static void bounded_latm_header_facts_and_actual_audio_resume() {
  using Reason = kirino::mmt::LATMHeaderReason;
  for (unsigned configuration : {2, 13, 0}) {
    const auto bytes = latm_fixture::loas(configuration);
    const auto h = kirino::mmt::inspect_latm_header(bytes);
    CHECK_EQ(h.reason, Reason::acquired_crc_unverified);
    CHECK_EQ(h.header.channels, configuration == 13 ? 24 : 2);
    CHECK_EQ(h.header.sample_rate, 48000u);
    CHECK_EQ(h.header.frame_samples, 1024u);
    CHECK_EQ(h.header.asc_end_bit - h.header.asc_begin_bit, configuration ? 16u : 72u);
  }
  CHECK_EQ(kirino::mmt::inspect_latm_header(latm_fixture::loas(8)).reason, Reason::malformed);
  CHECK_EQ(kirino::mmt::inspect_latm_header(latm_fixture::loas(13, true)).reason,
           Reason::missing_configuration);
  CHECK_EQ(kirino::mmt::inspect_latm_header(latm_fixture::loas(13, false, false)).reason,
           Reason::unsupported);
  auto truncated = latm_fixture::loas();
  truncated.pop_back();
  CHECK_EQ(kirino::mmt::inspect_latm_header(truncated).reason, Reason::incomplete);
  for (unsigned configuration : {2, 13, 0}) {
    std::vector<uint8_t> descriptors;
    mmt_fixture::descriptor(descriptors, 0x8011, {1, 0x10});
    mmt_fixture::descriptor(descriptors, 0x8014,
                            {0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
    mmt_fixture::timing_descriptors(descriptors, 1, 48000);
    std::vector<uint8_t> body{0xfc, 2, 0, 101, 0, 0, 1};
    mmt_fixture::asset(body, 0xf310, "mp4a", descriptors);
    std::vector<uint8_t> table{0x20, 8};
    mmt_fixture::append_u16(table, uint16_t(body.size()));
    table.insert(table.end(), body.begin(), body.end());
    auto wire = mmt_evidence_fixture::compressed(
        1, 0x60, mmt_fixture::signalling_mmtp(1, 0, mmt_package_fixture::pa(table)));
    auto audio = latm_fixture::loas(configuration);
    audio.erase(audio.begin(), audio.begin() + 3);
    auto media =
        mmt_fixture::tlv_for_mmtp(1, mmt_fixture::mmtp_packet(0xf310, 1, 100U << 16, true,
                                                              mmt_fixture::mpu_payload(1, audio)));
    wire.insert(wire.end(), media.begin(), media.end());
    for (unsigned i = 0; i < 8; ++i)
      input_test::pad_tlv(wire);
    fixture::MemorySource primary(wire), independent(wire);
    auto source = primary.source();
    KirinoInput *input = nullptr;
    CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
    KirinoDemuxConfig config{};
    KirinoDemux *demux = nullptr;
    const auto opened = kirino_demux_open_input(input, &config, &demux, nullptr);
    std::cerr << "LATM open config=" << configuration << " status=" << opened << '\n';
    CHECK_EQ(opened, KIRINO_OK);
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
    auto range_source = independent.source();
    KirinoInputConfig ic{};
    ic.identity = input->identity;
    KirinoInput *other = nullptr;
    CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
    CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
    KirinoResumeRequest request{};
    KirinoResumeReport report{};
    KirinoResumeProof *proof = nullptr;
    const auto status = kirino_demux_prepare_resume(demux, other, &request, &proof, &report);
    std::cerr << "LATM config=" << configuration << " status=" << status
              << " reason=" << report.reason << '\n';
    CHECK_EQ(status, configuration ? KIRINO_OK : KIRINO_AGAIN);
    if (!configuration)
      CHECK_EQ(report.reason, KIRINO_RESUME_AUDIO_STATE);
    kirino_resume_proof_release(proof);
    kirino_input_release(other);
    kirino_packet_release(packet);
    kirino_demux_destroy(demux);
    kirino_input_release(input);
  }
}

static void real_ring_wrap_and_fresh_parse_after_original_destruction() {
  struct RingSource {
    kirino::dvr::BytePageRing &ring;
    uint64_t cursor = 0;
    size_t reads = 0, seeks = 0;
    std::atomic<bool> cancelled{false};
    std::atomic<int> references{1};

    KirinoSource source() {
      return {this,
              [](void *p) {
                auto &s = *static_cast<RingSource *>(p);
                return KirinoSourceInfo{true, true, true, s.ring.end()};
              },
              [](void *p, uint8_t *out, size_t capacity) {
                auto &s = *static_cast<RingSource *>(p);
                ++s.reads;
                if (s.cancelled)
                  return KirinoReadResult{KIRINO_CANCELLED, 0, s.cursor};
                const auto offset = s.cursor;
                const auto count = s.ring.copy(offset, {out, capacity});
                s.cursor += count;
                return KirinoReadResult{count ? KIRINO_OK : KIRINO_END, count, offset};
              },
              [](void *p, int64_t offset, KirinoSeekWhence whence) {
                auto &s = *static_cast<RingSource *>(p);
                ++s.seeks;
                if (whence != KIRINO_SEEK_SET || offset < 0 || uint64_t(offset) < s.ring.begin() ||
                    uint64_t(offset) > s.ring.end())
                  return KirinoSeekResult{KIRINO_UNSUPPORTED, -1};
                s.cursor = uint64_t(offset);
                return KirinoSeekResult{KIRINO_OK, offset};
              },
              [](void *p) { static_cast<RingSource *>(p)->cancelled = true; },
              [](void *p) { ++static_cast<RingSource *>(p)->references; },
              [](void *p) { --static_cast<RingSource *>(p)->references; }};
    }
  };

  auto ring_budget = std::make_shared<kirino::dvr::Budget>(1024 * 1024);
  kirino::dvr::BytePageRing ring(188 * 64, ring_budget);
  std::vector<uint8_t> past(188 * 64 * 3, 0);
  ring.append(past, 0);
  const auto begin = ring.end();
  const auto wire = valid_wire();
  ring.append(wire, begin);
  CHECK_GT(ring.begin(), 0u);
  fixture::OffsetSource primary(wire, begin);
  auto source = primary.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_OK);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(demux, &packet), KIRINO_OK);
  kirino_packet_release(packet);
  RingSource range{ring, begin};
  auto range_source = range.source();
  KirinoInputConfig ic{};
  ic.identity = input->identity;
  KirinoInput *other = nullptr;
  CHECK_EQ(kirino_input_create(&range_source, &ic, &other), KIRINO_OK);
  CHECK_EQ(kirino_input_probe(other), KIRINO_OK);
  KirinoResumeRequest request{};
  KirinoResumeReport report{};
  KirinoResumeProof *proof = nullptr;
  CHECK_EQ(kirino_demux_prepare_resume(demux, other, &request, &proof, &report), KIRINO_OK);
  CHECK_EQ(report.raw_begin, begin);
  CHECK_GT(range.reads, 1u);
  CHECK_GT(range.seeks, 0u);
  auto expected = proof->value;
  auto *identity = input->identity;
  kirino_source_identity_retain(identity);
  kirino_input_release(other);
  kirino_demux_destroy(demux);
  kirino_input_release(input);
  ring.append(past, ring.end());
  CHECK_GT(ring.begin(), begin);
  const auto &view = expected->view;
  std::vector<uint8_t> bytes(size_t(view.raw_end - view.raw_begin));
  size_t copied = 0;
  CHECK_EQ(kirino_resume_proof_copy(proof, 0, bytes.data(), bytes.size(), &copied), KIRINO_OK);
  CHECK_EQ(copied, bytes.size());
  fixture::OffsetSource saved(bytes, view.raw_begin);
  auto saved_source = saved.source();
  kirino::mmt::Budget budget;
  {
    kirino::InputReader reader(saved_source);
    reader.begin(1024 * 1024, 64, 2000);
    CHECK_EQ(reader.seek(int64_t(view.raw_begin), KIRINO_SEEK_SET).status, KIRINO_OK);
    KirinoObservationID acquired{};
    CHECK_EQ(kirino::next_acquisition(*identity, acquired), KIRINO_OK);
    kirino::mmt::Parser fresh(acquired, identity->catalog, acquired.acquisition_epoch, budget);
    std::array<uint8_t, 128> buffer{};
    size_t matched = 0;
    for (;;) {
      const auto result = reader.read(buffer.data(), buffer.size());
      if (result.status == KIRINO_END)
        break;
      CHECK_EQ(result.status, KIRINO_OK);
      CHECK_EQ(fresh.feed(std::span(buffer).first(result.count), result.physical_offset),
               KIRINO_OK);
      for (;;) {
        std::shared_ptr<const kirino::mmt::Sample> sample;
        const auto status = fresh.next(sample);
        if (status == KIRINO_AGAIN || status == KIRINO_END)
          break;
        CHECK_EQ(status, KIRINO_OK);
        for (const auto &w : expected->witnesses)
          if (w.header.input_range == sample->header.input_range) {
            CHECK_EQ(w.configuration->data.transport, sample->configuration->data.transport);
            CHECK(kirino::mmt::TrackConfiguration::equivalent(w.configuration->data,
                                                              sample->configuration->data));
            CHECK_EQ(w.header.source_timing, sample->header.source_timing);
            auto *sha = av_sha_alloc();
            CHECK(sha);
            CHECK_EQ(av_sha_init(sha, 256), 0);
            av_sha_update(sha, sample->payload.data(), sample->payload.size());
            std::array<uint8_t, 32> digest{};
            av_sha_final(sha, digest.data());
            av_free(sha);
            CHECK_EQ(digest, w.digest);
            ++matched;
            CHECK_EQ(sample->header.source_timing->ntp, view.source_ntp);
          }
      }
    }
    CHECK_EQ(matched, expected->witnesses.size());
    CHECK_GT(reader.read_count(), 1u);
    reader.end();
  }
  CHECK_EQ(budget.usage().bytes, 0u);
  kirino_source_identity_release(identity);
  kirino_resume_proof_release(proof);
  expected.reset();
  CHECK_EQ(range.references, 1);
}

static void raw_witness_hash_matches_chained_sha256() {
  std::array<uint8_t, 2065> bytes{};
  for (size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<uint8_t>(i % 251);
  // SHA-256 of each previous digest, little-endian block length, and block.
  const std::array<uint8_t, 32> expected{0xaa, 0xe6, 0xd6, 0xb9, 0xec, 0x00, 0xf4, 0xe2,
                                         0x18, 0xb0, 0x47, 0x1a, 0xfb, 0xe2, 0x85, 0x71,
                                         0x77, 0x71, 0x1c, 0x8a, 0x20, 0x7d, 0x9f, 0xe0,
                                         0x5d, 0xee, 0xfc, 0xbf, 0xc5, 0x90, 0x37, 0xee};
  kirino::mmt::RawWitnessHash hash;
  hash.update(std::span(bytes).first(1000));
  hash.update(std::span(bytes).subspan(1000));
  CHECK(hash.value() == expected);
}

int main() {
  try {
    supplementary_declaration_refusal_does_not_change_replay_receipts();
    chronological_full_header_is_required_before_used_receipts();
    raw_witness_hash_matches_chained_sha256();
    primary_alias_is_rejected_before_io();
    independent_io_certifies_owned_raw_and_preserves_primary();
    refusals_preserve_primary_and_previous_proof();
    sparse_index_deduplicates_and_keeps_endpoints_under_pressure();
    suffix_from_an_actual_bootstrap_is_replayed_at_physical_offsets();
    bounded_latm_header_facts_and_actual_audio_resume();
    real_ring_wrap_and_fresh_parse_after_original_destruction();
    retained_old_and_new_proofs_share_the_actual_parent();
    physical_again_retries_obey_the_operation_read_cap();
    externally_released_old_metadata_does_not_corrupt_operation_admission();
    current_proof_expires_on_actual_configuration_change();
    exact_duration_evidence_does_not_invent_a_terminal_video_frame();
    duration_preserves_cancellation_and_rejects_wide_overflow();
    selected_audio_and_video_are_both_replayed_before_save_promotion();
    presentation_binding_rejects_local_dts_change_with_unchanged_source_facts();
    repeated_actual_receipt_keeps_semantics_and_rebased_presentation_is_bound();
    actual_missing_parameter_and_selected_subtitle_closure_refuse();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
