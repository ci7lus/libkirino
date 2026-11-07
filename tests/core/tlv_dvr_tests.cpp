// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "dvr/archive.hpp"
#include "dvr/tlv_index.hpp"
#include "input/input_internal.hpp"
#include "kirino/demux.h"
#include "kirino/dvr.h"
#include "mmt_live_fixture.hpp"
#include "ts_fixture.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>

namespace {
using Bytes = std::vector<uint8_t>;
using kirino::dvr::TLVIndex;
constexpr size_t part = 1024;
constexpr KirinoSourceID raw_source{901};
constexpr uint64_t reception = 3, revision = 4;

KirinoDVRLimits limits(uint64_t past, uint64_t future, uint64_t extra = 8 * 1024 * 1024) {
  KirinoDVRLimits l{};
  l.max_past_bytes = past;
  l.max_future_bytes = future;
  l.max_total_bytes = past + future + TLVIndex::parse_bytes + extra;
  l.max_index_bytes = 1024 * 1024;
  l.max_index_entries = 256;
  l.max_bootstrap_bytes = 65536;
  l.max_snapshot_bytes = 65536;
  l.max_readers = 4;
  l.max_reader_bytes = 65536;
  l.max_jobs = 4;
  l.max_export_pin_bytes = 65536;
  l.max_writer_queue_bytes = 65536;
  return l;
}

struct DVR {
  KirinoDVR *d = nullptr;

  explicit DVR(KirinoDVRLimits l) {
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_bind_source(d, raw_source, reception, revision, nullptr), KIRINO_OK);
  }

  ~DVR() { kirino_dvr_release(d); }

  // Odd chunk sizes split TLV headers and payloads across feeds.
  void feed(const Bytes &bytes, uint64_t offset, size_t chunk = 97) {
    for (size_t at = 0; at < bytes.size(); at += chunk) {
      const auto n = std::min(chunk, bytes.size() - at);
      CHECK_EQ(kirino_dvr_feed(d, bytes.data() + at, n, offset + at, nullptr), KIRINO_OK);
    }
  }

  KirinoDVRStatus status() const {
    KirinoDVRStatus s{};
    CHECK_EQ(kirino_dvr_status(d, &s), KIRINO_OK);
    return s;
  }
};

struct Snapshot {
  KirinoDVRSnapshot *s = nullptr;

  explicit Snapshot(KirinoDVR *d) { CHECK_EQ(kirino_dvr_snapshot(d, &s, nullptr), KIRINO_OK); }

  ~Snapshot() { kirino_dvr_snapshot_release(s); }

  const KirinoDVRSnapshotView &view() const { return *kirino_dvr_snapshot_view(s); }

  KirinoDVRPosition at(size_t range, int64_t milliseconds) const {
    KirinoDVRPosition p{};
    CHECK_EQ(kirino_dvr_position(s, range, {milliseconds, 1000, 0, true}, &p, nullptr), KIRINO_OK);
    return p;
  }
};

KirinoTime time_of(const KirinoDVRPosition &p) {
  return {p.tlv.pts, p.timescale, p.timeline_epoch, true};
}

bool same_time(KirinoTime a, KirinoTime b) {
  return __int128(a.value) * b.timescale == __int128(b.value) * a.timescale;
}

// A continued MMT timeline places a new acquisition by a whole-microsecond
// origin shift truncated onto the sample timescale, so its times can differ
// from the original by one tick plus one microsecond.
bool within_origin_rounding(KirinoTime a, KirinoTime b) {
  const auto seconds = [](KirinoTime t) { return double(t.value) / t.timescale; };
  return std::abs(seconds(a) - seconds(b)) <= 1.0 / std::min(a.timescale, b.timescale) + 1e-6;
}

// Everything a new MMT demux yields from a source, as (time, payload).
struct Sample {
  KirinoTime pts;
  bool random_access;
  Bytes payload;
  uint64_t begin;
};

std::vector<Sample> demux_all(KirinoSource source, KirinoSourceIdentity *identity,
                              const KirinoDVRClockBinding *clock = nullptr, size_t limit = 64) {
  KirinoInputConfig ic{};
  ic.identity = identity;
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, &ic, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  config.input = input;
  config.dvr_clock = clock;
  KirinoDemux *demux = nullptr;
  const auto opened = kirino_demux_open(&source, &config, &demux);
  std::vector<Sample> out;
  if (opened == KIRINO_OK) {
    for (size_t n = 0; n < limit; ++n) {
      KirinoPacket *packet = nullptr;
      if (kirino_demux_next(demux, &packet) != KIRINO_OK)
        break;
      const auto &v = *kirino_packet_view(packet);
      out.push_back(
          {v.pts, v.random_access, Bytes(v.payload, v.payload + v.payload_size), v.input_begin});
      kirino_packet_release(packet);
    }
    kirino_demux_destroy(demux);
  }
  kirino_input_release(input);
  if (opened != KIRINO_OK)
    std::cerr << "demux open status=" << opened << (clock ? " (history reader)" : "") << '\n';
  CHECK_EQ(opened, KIRINO_OK);
  return out;
}

const TLVIndex::Point *latest_rap(KirinoDVR *d) {
  const TLVIndex::Point *found = nullptr;
  for (const auto &p : d->tlv_index()->points())
    if (p.kind == KIRINO_MEDIA_VIDEO && p.random_access && p.bootstrap)
      found = &p;
  return found;
}

void identifies_tlv_and_retains_original_aligned_bytes() {
  const auto wire = mmt_live_fixture::live_wire(6);
  DVR dvr(limits(64 * 1024, 64 * 1024));
  dvr.feed(wire, 0);
  const auto status = dvr.status();
  CHECK(status.transport_identified);
  CHECK_EQ(status.transport, KIRINO_DVR_TRANSPORT_TLV);
  CHECK(status.history_enabled);
  CHECK_EQ(status.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(dvr.d->received_end, wire.size());
  Bytes retained(wire.size());
  CHECK_EQ(dvr.d->store->copy(0, retained), wire.size());
  CHECK(retained == wire);
  size_t raps = 0;
  for (const auto &p : dvr.d->tlv_index()->points()) {
    if (p.kind != KIRINO_MEDIA_VIDEO || !p.random_access)
      continue;
    CHECK(p.bootstrap);
    CHECK_EQ(*p.bootstrap % part, 0u);
    CHECK_EQ(wire[*p.bootstrap], 0x7f);
    CHECK_GT(p.begin, *p.bootstrap);
    CHECK_EQ(p.position.transport, KIRINO_DVR_TRANSPORT_TLV);
    ++raps;
  }
  // The last access unit completes only when the next one starts.
  CHECK_EQ(raps, 5u);
  Snapshot snapshot(dvr.d);
  CHECK_EQ(snapshot.view().range_count, 1u);
  const auto &range = snapshot.view().ranges[0];
  CHECK_EQ(range.begin.transport, KIRINO_DVR_TRANSPORT_TLV);
  CHECK(same_time(time_of(range.begin), {0, 1, 0, true}));
  CHECK_GT(time_of(range.end).value * 1, 0);
  CHECK(same_time(time_of(range.end), {4 * 180000 + 1, 180000, 0, true}));
}

void reader_restart_is_reproduced_by_a_new_parser() {
  const auto wire = mmt_live_fixture::live_wire(6);
  const auto original = [&] {
    fixture::MemorySource memory(wire);
    KirinoSourceIdentity *identity = nullptr;
    CHECK_EQ(kirino_source_identity_create(&identity), KIRINO_OK);
    auto out = demux_all(memory.source(), identity);
    kirino_source_identity_release(identity);
    return out;
  }();
  DVR dvr(limits(64 * 1024, 64 * 1024));
  dvr.feed(wire, 0);
  CHECK_EQ(kirino_dvr_finish(dvr.d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  Snapshot snapshot(dvr.d);
  const auto position = snapshot.at(0, 2500);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &position, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(reader.clock.transport, KIRINO_DVR_TRANSPORT_TLV);
  CHECK_EQ(reader.clock.coordinate_kind, KIRINO_DVR_NORMALIZED_TLV);
  CHECK_EQ(reader.clock.bootstrap_begin, 2 * part);
  CHECK(reader.clock.tlv.has_timeline_origin);
  CHECK(same_time(time_of(reader.access_point), {2, 1, 0, true}));
  CHECK(same_time(reader.clock.tlv.target, {2500, 1000, 0, true}));
  const auto replay =
      demux_all(kirino_dvr_reader_source(reader.reader), kirino_dvr_identity(dvr.d), &reader.clock);
  kirino_dvr_reader_release(reader.reader);
  CHECK(!replay.empty());
  CHECK(replay.front().random_access);
  CHECK_EQ(replay.front().begin, reader.access_point.tlv.tlv_offset);
  CHECK(same_time(replay.front().pts, time_of(reader.access_point)));
  // The replayed access units equal the original parse at the same times.
  for (const auto &sample : replay) {
    auto match = std::find_if(original.begin(), original.end(),
                              [&](const auto &o) { return same_time(o.pts, sample.pts); });
    CHECK(match != original.end());
    CHECK(match->payload == sample.payload);
  }
  // MPUs 3..6 from the bootstrap of MPU 3 to the end of input.
  CHECK_EQ(original.size(), 6u);
  CHECK_EQ(replay.size(), 4u);
}

void reader_rejects_a_foreign_ts_binding_and_ts_rejects_tlv() {
  const auto wire = mmt_live_fixture::live_wire(3);
  DVR dvr(limits(64 * 1024, 0));
  dvr.feed(wire, 0);
  CHECK_EQ(kirino_dvr_finish(dvr.d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  Snapshot snapshot(dvr.d);
  auto position = snapshot.at(0, 0);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &position, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
  auto clock = reader.clock;
  clock.transport = KIRINO_DVR_TRANSPORT_TS;
  auto source = kirino_dvr_reader_source(reader.reader);
  KirinoInputConfig ic{};
  ic.identity = kirino_dvr_identity(dvr.d);
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, &ic, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  config.input = input;
  config.dvr_clock = &clock;
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &demux), KIRINO_UNSUPPORTED);
  kirino_input_release(input);
  kirino_dvr_reader_release(reader.reader);
  // A TS position is a different transport's coordinate.
  position.transport = KIRINO_DVR_TRANSPORT_TS;
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &position, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_STALE_IDENTITY);
}

void past_window_wraps_and_evicts_slow_readers() {
  DVR dvr(limits(4 * part, 0));
  dvr.feed(mmt_live_fixture::live_wire(3), 0);
  Snapshot early(dvr.d);
  CHECK_EQ(early.view().range_count, 1u);
  const auto oldest = early.at(0, 0);
  KirinoDVRReaderResult slow{};
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &oldest, &slow, nullptr), KIRINO_OK);
  CHECK_EQ(slow.reason, KIRINO_DVR_AVAILABLE);
  dvr.feed(mmt_live_fixture::live_wire(6, 4), 3 * part);
  CHECK_EQ(dvr.status().reason, KIRINO_DVR_AVAILABLE);
  CHECK(dvr.d->store->begin() > 0);
  uint8_t buffer[512];
  const auto result =
      kirino_dvr_reader_source(slow.reader).read(slow.reader, buffer, sizeof buffer);
  CHECK_EQ(result.status, KIRINO_LIMIT);
  CHECK_EQ(kirino_dvr_reader_reason(slow.reader), KIRINO_DVR_POSITION_EVICTED);
  kirino_dvr_reader_release(slow.reader);
  KirinoDVRReaderResult evicted{};
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &oldest, &evicted, nullptr), KIRINO_OK);
  CHECK_EQ(evicted.reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  Snapshot later(dvr.d);
  CHECK_EQ(later.view().range_count, 1u);
  CHECK_LE(dvr.d->store->begin(), later.view().retained_begin);
  // Every remaining range begins at an access point whose bootstrap is retained.
  const auto &begin = later.view().ranges[0].begin;
  CHECK(time_of(begin).value >= 6 * 180000);
  CHECK_LE(later.view().retained_begin, begin.tlv.tlv_offset);
  // Index entries stay within the configured count.
  CHECK(dvr.d->tlv_index()->points().size() <= dvr.d->limits.max_index_entries);
}

void lost_bootstrap_is_not_playable() {
  DVR dvr(limits(64 * 1024, 0));
  dvr.feed(mmt_live_fixture::live_wire(4), 0);
  const auto *rap = latest_rap(dvr.d);
  CHECK(rap);
  auto position = rap->position;
  const auto bootstrap = *rap->bootstrap;
  CHECK(dvr.d->tlv_index()->entry(position, 0, dvr.d->store->end()));
  // Trimming one byte past the bootstrap keeps the access unit but not its
  // signalling and IP header context.
  dvr.d->tlv_index()->trim(bootstrap + 1);
  CHECK(!dvr.d->tlv_index()->entry(position, bootstrap + 1, dvr.d->store->end()));
  CHECK_EQ(dvr.d->tlv_index()->range_count(bootstrap + 1, dvr.d->store->end()), 0u);
}

KirinoDVRSourcePosition presented(KirinoDVR *d, const TLVIndex::Point &p) {
  KirinoDVRSourcePosition proof{};
  proof.reception_id = reception;
  proof.connection_revision = revision;
  proof.raw_observation = {raw_source, 1};
  proof.transport = KIRINO_DVR_TRANSPORT_TLV;
  proof.tlv_time = {p.position.tlv.pts, p.position.timescale, 7, true};
  proof.tlv_raw_offset = p.begin;
  proof.has_timeline_origin = true;
  proof.timeline_origin_us = *d->tlv_index()->timeline_origin();
  return proof;
}

void presented_position_enters_seals_and_returns_to_live() {
  for (bool zero_future : {false, true}) {
    DVR dvr(limits(64 * 1024, zero_future ? 0 : 2 * part));
    dvr.feed(mmt_live_fixture::live_wire(3), 0);
    const auto *rap = latest_rap(dvr.d);
    CHECK(rap);
    KirinoDVRPositionResult resolved{};
    auto proof = presented(dvr.d, *rap);
    CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &proof, &resolved, nullptr), KIRINO_OK);
    CHECK_EQ(resolved.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(resolved.position.tlv.tlv_offset, rap->begin);
    CHECK(same_time(time_of(resolved.position), rap->time()));
    // Another connection's proof is stale.
    auto stale = proof;
    ++stale.connection_revision;
    KirinoDVRPositionResult rejected{};
    CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &stale, &rejected, nullptr), KIRINO_OK);
    CHECK_EQ(rejected.reason, KIRINO_DVR_STALE_IDENTITY);
    // A presented time on a later playback origin is moved onto the index timeline.
    auto shifted = proof;
    shifted.timeline_origin_us -= 1000000;
    shifted.tlv_time.value += 180000;
    CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &shifted, &rejected, nullptr), KIRINO_OK);
    CHECK_EQ(rejected.reason, KIRINO_DVR_AVAILABLE);
    CHECK(same_time(time_of(rejected.position), rap->time()));

    // Abort leaves the rolling window and admission unchanged.
    KirinoDVRPreparedEntry *entry = nullptr;
    CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &resolved.position, &entry, nullptr), KIRINO_OK);
    CHECK_EQ(dvr.d->reader_count, 1u);
    kirino_dvr_entry_abort(entry);
    kirino_dvr_entry_release(entry);
    CHECK_EQ(dvr.d->reader_count, 0u);
    CHECK_EQ(dvr.d->window.state, KIRINO_DVR_ROLLING);

    CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &resolved.position, &entry, nullptr), KIRINO_OK);
    const auto *view = kirino_dvr_entry_view(entry);
    CHECK(view);
    CHECK_EQ(view->clock.transport, KIRINO_DVR_TRANSPORT_TLV);
    CHECK_EQ(view->clock.bootstrap_begin, *rap->bootstrap);
    KirinoDVREntryResult committed{};
    CHECK_EQ(kirino_dvr_entry_commit(entry, &committed, nullptr), KIRINO_OK);
    kirino_dvr_entry_release(entry);
    CHECK_EQ(committed.window.state, zero_future ? KIRINO_DVR_SEALED : KIRINO_DVR_ACTIVE);
    if (!zero_future) {
      KirinoDVRPlaybackSelection selection{};
      selection.scope = resolved.position;
      selection.has_video = true;
      KirinoDVREdgeResult edge{};
      CHECK_EQ(kirino_dvr_live_edge(dvr.d, &selection, &edge, nullptr), KIRINO_OK);
      CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
      // Catch-up completes only within the tolerance of the edge.
      CHECK_EQ(kirino_dvr_complete_catch_up(dvr.d, &selection, {0, 1, 0, true}, {1, 10, 0, true},
                                            &edge, nullptr),
               KIRINO_OK);
      CHECK(!edge.completed);
      CHECK_EQ(kirino_dvr_complete_catch_up(dvr.d, &selection, {-1, 1, 0, true}, {1, 10, 0, true},
                                            &edge, nullptr),
               KIRINO_OK);
      CHECK_EQ(edge.reason, KIRINO_DVR_POSITION_EVICTED);
      // The future window seals once the input passes the anchor plus F.
      dvr.feed(mmt_live_fixture::live_wire(4, 4), 3 * part);
      CHECK_EQ(dvr.d->window.state, KIRINO_DVR_SEALED);
      CHECK_EQ(dvr.d->window.reason, KIRINO_DVR_FUTURE_LIMIT);
      CHECK_EQ(dvr.status().last_history_end.kind, KIRINO_DVR_HISTORY_FUTURE_LIMIT);
      CHECK_EQ(kirino_dvr_live_edge(dvr.d, &selection, &edge, nullptr), KIRINO_OK);
      CHECK_EQ(edge.reason, KIRINO_DVR_FUTURE_LIMIT);
    }
    // The reader ends at the sealed limit rather than waiting.
    uint8_t buffer[4096];
    KirinoReadResult read{};
    auto source = kirino_dvr_reader_source(committed.reader);
    do
      read = source.read(committed.reader, buffer, sizeof buffer);
    while (read.status == KIRINO_OK);
    CHECK_EQ(read.status, KIRINO_END);
    CHECK_LE(read.physical_offset, dvr.d->window.limit_offset);
    kirino_dvr_reader_release(committed.reader);
    kirino_dvr_snapshot_release(committed.snapshot);
  }
}

void catch_up_at_the_edge_returns_to_rolling() {
  DVR dvr(limits(64 * 1024, 64 * 1024));
  dvr.feed(mmt_live_fixture::live_wire(4), 0);
  const auto *rap = latest_rap(dvr.d);
  KirinoDVRPositionResult resolved{};
  auto proof = presented(dvr.d, *rap);
  CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &proof, &resolved, nullptr), KIRINO_OK);
  KirinoDVRPreparedEntry *entry = nullptr;
  KirinoDVREntryResult committed{};
  CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &resolved.position, &entry, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_entry_commit(entry, &committed, nullptr), KIRINO_OK);
  kirino_dvr_entry_release(entry);
  KirinoDVRPlaybackSelection selection{};
  selection.scope = resolved.position;
  selection.has_video = true;
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_live_edge(dvr.d, &selection, &edge, nullptr), KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(kirino_dvr_complete_catch_up(dvr.d, &selection, time_of(edge.edge), {1, 10, 0, true},
                                        &edge, nullptr),
           KIRINO_OK);
  CHECK(edge.completed);
  CHECK_EQ(dvr.d->window.state, KIRINO_DVR_ROLLING);
  kirino_dvr_reader_release(committed.reader);
  kirino_dvr_snapshot_release(committed.snapshot);
}

void restart_bound_starts_a_new_history_and_rejects_old_positions() {
  DVR dvr(limits(64 * 1024, 64 * 1024));
  dvr.feed(mmt_live_fixture::live_wire(3), 0);
  Snapshot before(dvr.d);
  const auto old = before.at(0, 0);
  const auto old_id = dvr.d->id;
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &old, &reader, nullptr), KIRINO_OK);
  KirinoDVRFailureDetail detail{};
  CHECK_EQ(kirino_dvr_restart_bound(dvr.d, raw_source, reception, revision + 1, &detail),
           KIRINO_INVALID_DATA);
  kirino_dvr_reader_release(reader.reader);
  CHECK_EQ(kirino_dvr_restart_bound(dvr.d, raw_source, reception, revision + 1, &detail),
           KIRINO_OK);
  CHECK(dvr.d->id != old_id);
  CHECK_EQ(dvr.status().transport, KIRINO_DVR_TRANSPORT_TLV);
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &old, &reader, nullptr), KIRINO_OK);
  CHECK_EQ(reader.reason, KIRINO_DVR_STALE_IDENTITY);
  // The retained old snapshot keeps its ranges.
  CHECK_EQ(before.view().range_count, 1u);
  // The new reception is indexed from its own bootstrap.
  dvr.feed(mmt_live_fixture::live_wire(3), 0);
  Snapshot after(dvr.d);
  CHECK_EQ(after.view().range_count, 1u);
  CHECK_EQ(after.view().ranges[0].begin.dvr_id, dvr.d->id);
}

void resumed_capture_keeps_history_and_drops_partial_tlv() {
  DVR dvr(limits(64 * 1024, part));
  const auto wire = mmt_live_fixture::live_wire(3);
  dvr.feed(wire, 0);
  const auto *rap = latest_rap(dvr.d);
  KirinoDVRPositionResult resolved{};
  auto proof = presented(dvr.d, *rap);
  CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &proof, &resolved, nullptr), KIRINO_OK);
  KirinoDVRPreparedEntry *entry = nullptr;
  KirinoDVREntryResult committed{};
  CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &resolved.position, &entry, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_entry_commit(entry, &committed, nullptr), KIRINO_OK);
  kirino_dvr_entry_release(entry);
  const auto more = mmt_live_fixture::live_wire(3, 4);
  dvr.feed(more, wire.size());
  CHECK_EQ(dvr.d->window.state, KIRINO_DVR_SEALED);
  Snapshot sealed(dvr.d);
  const auto retained_begin = dvr.d->store->begin(), retained_end = dvr.d->store->end();
  Bytes retained(size_t(retained_end - retained_begin));
  dvr.d->store->copy(retained_begin, retained);
  const auto points = dvr.d->tlv_index()->points().size();
  // Capture detaches mid-packet.
  const auto next = mmt_live_fixture::live_wire(2, 7);
  const auto end = wire.size() + more.size();
  CHECK_EQ(kirino_dvr_feed(dvr.d, next.data(), 100, end, nullptr), KIRINO_OK);
  KirinoDVRFailureDetail detail{};
  CHECK_EQ(kirino_dvr_resume_capture(dvr.d, raw_source, reception, revision + 1, &detail),
           KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_dvr_resume_capture(dvr.d, raw_source, reception, revision, &detail), KIRINO_OK);
  CHECK_EQ(dvr.d->tlv_framer->buffered_bytes(), 0u);
  // The resumed connection starts at a later raw offset with a complete packet.
  const auto skipped = end + 5000;
  dvr.feed(next, skipped);
  CHECK_EQ(dvr.status().reason, KIRINO_DVR_FUTURE_LIMIT);
  Snapshot resumed(dvr.d);
  CHECK_EQ(resumed.view().range_count, sealed.view().range_count);
  CHECK(std::memcmp(&resumed.view().ranges[0], &sealed.view().ranges[0], sizeof(KirinoDVRRange)) ==
        0);
  CHECK_EQ(dvr.d->tlv_index()->points().size(), points);
  Bytes after(retained.size());
  dvr.d->store->copy(retained_begin, after);
  CHECK(after == retained);
  CHECK_EQ(dvr.d->store->end(), retained_end);
  // The committed reader still replays the same history from its bootstrap.
  const auto replay = demux_all(kirino_dvr_reader_source(committed.reader),
                                kirino_dvr_identity(dvr.d), &committed.clock);
  CHECK(!replay.empty());
  CHECK(same_time(replay.front().pts, rap->time()));
  kirino_dvr_reader_release(committed.reader);
  kirino_dvr_snapshot_release(committed.snapshot);
}

void damaged_bytes_start_a_new_timeline() {
  DVR dvr(limits(64 * 1024, 0));
  const auto first = mmt_live_fixture::live_wire(3);
  dvr.feed(first, 0);
  const Bytes damage(200, 0);
  dvr.feed(damage, first.size());
  const auto second = mmt_live_fixture::live_wire(3, 4);
  dvr.feed(second, first.size() + damage.size());
  // Damaged bytes are dropped; retained TLV stays aligned.
  CHECK_EQ(dvr.d->received_end, first.size() + second.size());
  Snapshot snapshot(dvr.d);
  CHECK_EQ(snapshot.view().range_count, 2u);
  const auto &a = snapshot.view().ranges[0], &b = snapshot.view().ranges[1];
  CHECK(a.begin.timeline_epoch != b.begin.timeline_epoch);
  CHECK_EQ(dvr.d->index->boundary_end(a.begin.service, a.begin.timeline_epoch, UINT64_MAX),
           first.size());
  // A reader in the first timeline stops at its boundary.
  auto position = snapshot.at(0, 0);
  CHECK_EQ(kirino_dvr_finish(dvr.d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(dvr.d, &position, &reader, nullptr), KIRINO_OK);
  uint8_t buffer[4096];
  KirinoReadResult read{};
  auto source = kirino_dvr_reader_source(reader.reader);
  do
    read = source.read(reader.reader, buffer, sizeof buffer);
  while (read.status == KIRINO_OK);
  CHECK_EQ(read.status, KIRINO_SOURCE_CHANGED);
  CHECK_EQ(kirino_dvr_reader_reason(reader.reader), KIRINO_DVR_TIMELINE_BOUNDARY);
  CHECK_EQ(read.physical_offset, first.size());
  kirino_dvr_reader_release(reader.reader);
}

void disabled_history_and_ts_jobs_are_explicit() {
  {
    DVR dvr(limits(0, 0));
    dvr.feed(mmt_live_fixture::live_wire(2), 0);
    const auto status = dvr.status();
    CHECK(!status.history_enabled);
    CHECK(status.transport_identified);
    CHECK_EQ(status.transport, KIRINO_DVR_TRANSPORT_TLV);
    Snapshot snapshot(dvr.d);
    CHECK_EQ(snapshot.view().reason, KIRINO_DVR_DISABLED);
    CHECK_EQ(snapshot.view().range_count, 0u);
    KirinoTSWriteJob *job = nullptr;
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    CHECK_EQ(kirino_dvr_record_create(dvr.d, &start, "/nonexistent/tlv.ts", nullptr, &job, nullptr),
             KIRINO_UNSUPPORTED);
  }
  DVR dvr(limits(64 * 1024, 0));
  dvr.feed(mmt_live_fixture::live_wire(3), 0);
  Snapshot snapshot(dvr.d);
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(dvr.d, &snapshot.view().ranges[0], "/nonexistent/tlv.ts",
                                    nullptr, &job, nullptr),
           KIRINO_UNSUPPORTED);
  CHECK(!job);
}

void parser_budget_failure_keeps_status_and_capture() {
  auto l = limits(64 * 1024, 0);
  l.max_total_bytes = 64 * 1024 + 2 * 1024 * 1024;
  DVR dvr(l);
  dvr.feed(mmt_live_fixture::live_wire(3), 0);
  const auto status = dvr.status();
  CHECK_EQ(status.transport, KIRINO_DVR_TRANSPORT_TLV);
  CHECK_EQ(status.reason, KIRINO_DVR_LIMIT);
  CHECK_EQ(status.window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(status.last_history_end.kind, KIRINO_DVR_HISTORY_FAILURE);
  CHECK(status.last_history_end.detail.has_resource);
  CHECK_EQ(status.last_history_end.detail.resource.kind, KIRINO_DVR_RESOURCE_TOTAL);
  CHECK(!status.finished);
  // Input continues to be accepted after the history failure.
  dvr.feed(mmt_live_fixture::live_wire(1, 4), 3 * part);
  CHECK(!dvr.status().finished);
}

// Optional: a local BS 4K/8K capture. Absent fixtures are reported, not passed.
bool local_capture_restarts_with_a_new_parser() {
  bool any = false;
  for (const char *name : {"bs4k-sdr.mmts", "bs8k-multichannel.mmts"}) {
    const auto path = std::filesystem::path(KIRINO_TEST_ROOT) / ".local/fixtures" / name;
    if (!std::filesystem::exists(path)) {
      std::cerr << "tlv_dvr: local fixture " << name << " unavailable (not run)\n";
      continue;
    }
    any = true;
    std::ifstream file(path, std::ios::binary);
    constexpr size_t bytes = 48 * 1024 * 1024;
    Bytes wire(bytes);
    file.read(reinterpret_cast<char *>(wire.data()), std::streamsize(bytes));
    wire.resize(size_t(file.gcount()));
    auto l = limits(64 * 1024 * 1024, 0);
    l.max_index_entries = 8192;
    l.max_index_bytes = 2 * 1024 * 1024;
    DVR dvr(l);
    dvr.feed(wire, 0, 256 * 1024);
    CHECK_EQ(kirino_dvr_finish(dvr.d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
    const auto status = dvr.status();
    CHECK_EQ(status.transport, KIRINO_DVR_TRANSPORT_TLV);
    CHECK_EQ(status.reason, KIRINO_DVR_INPUT_ENDED);
    Snapshot snapshot(dvr.d);
    CHECK_LE(1u, snapshot.view().range_count);
    uint64_t largest = 0;
    size_t raps = 0;
    for (const auto &p : dvr.d->tlv_index()->points())
      if (p.kind == KIRINO_MEDIA_VIDEO && p.random_access && p.bootstrap) {
        largest = std::max(largest, p.begin - *p.bootstrap);
        ++raps;
      }
    const auto &range = snapshot.view().ranges[0];
    const auto begin = time_of(range.begin), end = time_of(range.end);
    std::cerr << "tlv_dvr: " << name << " bytes=" << wire.size() << " raps=" << raps
              << " points=" << dvr.d->tlv_index()->points().size()
              << " max_bootstrap_distance=" << largest
              << " range=" << double(begin.value) / begin.timescale << ".."
              << double(end.value) / end.timescale
              << " index_bytes=" << dvr.d->tlv_index()->resident_bytes() << '\n';
    CHECK_LE(2u, raps);
    const auto milliseconds = [](KirinoTime t) {
      return int64_t(__int128(t.value) * 1000 / t.timescale);
    };
    KirinoTime middle{(milliseconds(begin) + milliseconds(end)) / 2, 1000, 0, true};
    KirinoDVRPosition position{};
    CHECK_EQ(kirino_dvr_position(snapshot.s, 0, middle, &position, nullptr), KIRINO_OK);
    KirinoDVRReaderResult reader{};
    CHECK_EQ(kirino_dvr_reader_create(dvr.d, &position, &reader, nullptr), KIRINO_OK);
    CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
    const auto replay = demux_all(kirino_dvr_reader_source(reader.reader),
                                  kirino_dvr_identity(dvr.d), &reader.clock, 1000);
    kirino_dvr_reader_release(reader.reader);
    CHECK(!replay.empty());
    const auto video = std::find_if(replay.begin(), replay.end(), [&](const auto &s) {
      return s.begin == reader.access_point.tlv.tlv_offset;
    });
    CHECK(video != replay.end());
    CHECK(video->random_access);
    std::cerr << "tlv_dvr: " << name << " replay pts=" << video->pts.value << '/'
              << video->pts.timescale << " index pts=" << reader.access_point.tlv.pts << '/'
              << reader.access_point.timescale << '\n';
    CHECK(within_origin_rounding(video->pts, time_of(reader.access_point)));
  }
  if (!any)
    std::cerr << "tlv_dvr: local capture check not run\n";
  return any;
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc > 1 && std::string_view(argv[1]) == "--local")
      return local_capture_restarts_with_a_new_parser() ? 0 : 77;
    identifies_tlv_and_retains_original_aligned_bytes();
    reader_restart_is_reproduced_by_a_new_parser();
    reader_rejects_a_foreign_ts_binding_and_ts_rejects_tlv();
    past_window_wraps_and_evicts_slow_readers();
    lost_bootstrap_is_not_playable();
    presented_position_enters_seals_and_returns_to_live();
    catch_up_at_the_edge_returns_to_rolling();
    restart_bound_starts_a_new_history_and_rejects_old_positions();
    resumed_capture_keeps_history_and_drops_partial_tlv();
    damaged_bytes_start_a_new_timeline();
    disabled_history_and_ts_jobs_are_explicit();
    parser_budget_failure_keeps_status_and_capture();
    std::cerr << "tlv_dvr: 12 passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
