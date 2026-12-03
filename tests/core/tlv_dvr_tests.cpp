// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "dvr/archive.hpp"
#include "dvr/tlv_index.hpp"
#include "input/input_internal.hpp"
#include "kirino/demux.h"
#include "kirino/dvr.h"
#include "latm_initialization_fixture.hpp"
#include "mmt_live_fixture.hpp"
#include "ts_fixture.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <tuple>

namespace {
using Bytes = std::vector<uint8_t>;
using kirino::dvr::TLVIndex;
constexpr uint64_t part = 1024;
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
  config.dvr_clock = clock;
  KirinoDemux *demux = nullptr;
  const auto opened = kirino_demux_open_input(input, &config, &demux, nullptr);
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
    CHECK_EQ(dvr.d->tlv_index()->position(p).transport, KIRINO_DVR_TRANSPORT_TLV);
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
  config.dvr_clock = &clock;
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &demux, nullptr), KIRINO_UNSUPPORTED);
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
  auto position = dvr.d->tlv_index()->position(*rap);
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
  proof.tlv_time = {d->tlv_index()->position(p).tlv.pts, d->tlv_index()->position(p).timescale, 7,
                    true};
  proof.tlv_raw_offset = p.begin;
  proof.has_timeline_origin = true;
  proof.timeline_origin_us = *d->tlv_index()->timeline_origin();
  return proof;
}

void first_access_position_accepts_only_same_acquisition_rounding() {
  DVR dvr(limits(64 * 1024, 0));
  dvr.feed(mmt_live_fixture::live_wire(3), 0);
  const auto point = dvr.d->tlv_index()->points().front();
  CHECK(point.playback_accessible());
  CHECK(point.bootstrap);
  auto proof = presented(dvr.d, point);
  proof.raw_observation.source = kirino_source_identity_id(kirino_dvr_identity(dvr.d));
  const auto resolve = [&](KirinoDVRSourcePosition value) {
    KirinoDVRPositionResult result{};
    CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &value, &result, nullptr), KIRINO_OK);
    return result;
  };
  for (const auto [scale, delta, available] : {std::tuple{180000, -1, true},
                                               {180000, 1, true},
                                               {180000, -2, false},
                                               {1000000, -6, true},
                                               {1000000, -7, false}}) {
    auto rounded = proof;
    rounded.tlv_time = {delta, scale, point.epoch, true};
    auto result = resolve(rounded);
    std::cerr << "tlv_dvr first access rounding: delta=" << delta << '/' << scale
              << " reason=" << result.reason << '\n';
    CHECK_EQ(result.reason, available ? KIRINO_DVR_AVAILABLE : KIRINO_DVR_POSITION_UNAVAILABLE);
    if (!available)
      continue;
    CHECK_EQ(result.position.tlv.tlv_offset, point.begin);
    CHECK(same_time(time_of(result.position), delta < 0 ? point.time() : rounded.tlv_time));
    KirinoDVRReaderResult reader{};
    CHECK_EQ(kirino_dvr_reader_create(dvr.d, &result.position, &reader, nullptr), KIRINO_OK);
    CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
    kirino_dvr_reader_release(reader.reader);
  }
  auto early = proof;
  --early.tlv_time.value;
  auto neighbor = early;
  ++neighbor.tlv_raw_offset;
  CHECK_EQ(resolve(neighbor).reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  auto raw = early;
  raw.raw_observation.source = raw_source;
  CHECK_EQ(resolve(raw).reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  auto other_origin = early;
  ++other_origin.timeline_origin_us;
  CHECK_EQ(resolve(other_origin).reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  auto stale = early;
  ++stale.connection_revision;
  CHECK_EQ(resolve(stale).reason, KIRINO_DVR_STALE_IDENTITY);
  auto missing_epoch = early;
  missing_epoch.raw_observation.acquisition_epoch = 0;
  CHECK_EQ(resolve(missing_epoch).reason, KIRINO_DVR_STALE_IDENTITY);
  dvr.d->tlv_index()->trim(*point.bootstrap + 1);
  CHECK_EQ(resolve(early).reason, KIRINO_DVR_POSITION_UNAVAILABLE);
  dvr.d->tlv_index()->trim(point.begin + 1);
  CHECK_EQ(resolve(early).reason, KIRINO_DVR_POSITION_UNAVAILABLE);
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
    KirinoDVRPreparedEntry *entry = nullptr;
    // An origin shift of 12,527 microseconds is 2,254.86 ticks at 180 kHz.
    CHECK_EQ(proof.tlv_time.timescale, 180000);

    struct PlaybackShift {
      int64_t origin_us, pts_ticks;
    };

    constexpr PlaybackShift shifts[] = {{-1000000, 180000}, {12527, -2255}, {-12527, 2255}};
    for (const auto [origin_us, pts_ticks] : shifts) {
      auto shifted = proof;
      shifted.timeline_origin_us += origin_us;
      shifted.tlv_time.value += pts_ticks;
      KirinoDVRPositionResult result{};
      CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &shifted, &result, nullptr), KIRINO_OK);
      CHECK_EQ(result.reason, KIRINO_DVR_AVAILABLE);
      CHECK_EQ(result.position.tlv.tlv_offset, rap->begin);
      CHECK(same_time(time_of(result.position), rap->time()));

      CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &result.position, &entry, nullptr), KIRINO_OK);
      const auto *view = kirino_dvr_entry_view(entry);
      CHECK(view);
      CHECK_EQ(view->access_point.tlv.tlv_offset, rap->begin);
      CHECK_EQ(dvr.d->reader_count, 1u);
      kirino_dvr_entry_abort(entry);
      kirino_dvr_entry_release(entry);
      CHECK_EQ(dvr.d->reader_count, 0u);
      CHECK_EQ(dvr.d->window.state, KIRINO_DVR_ROLLING);
    }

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

void fixed_window_releases_older_index_capacity_for_catch_up() {
  auto l = limits(4 * part, 12 * part);
  l.max_index_entries = 8;
  DVR dvr(l);
  dvr.feed(mmt_live_fixture::live_wire(9), 0);
  Snapshot held(dvr.d);
  const auto old_begin = held.view().ranges[0].begin;
  const auto position = dvr.d->tlv_index()->position(*latest_rap(dvr.d));
  KirinoDVRPreparedEntry *entry = nullptr;
  KirinoDVREntryResult committed{};
  CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &position, &entry, nullptr), KIRINO_OK);
  const auto prepared_clock = kirino_dvr_entry_view(entry)->clock;
  CHECK_EQ(kirino_dvr_entry_commit(entry, &committed, nullptr), KIRINO_OK);
  kirino_dvr_entry_release(entry);
  CHECK_GT(committed.window.begin_offset, old_begin.tlv.tlv_offset);
  CHECK_EQ(committed.window.state, KIRINO_DVR_ACTIVE);
  dvr.feed(mmt_live_fixture::live_wire(2, 10), 9 * part);
  const auto status = dvr.status();
  CHECK_EQ(status.window.state, KIRINO_DVR_ACTIVE);
  CHECK_EQ(status.reason, KIRINO_DVR_AVAILABLE);
  CHECK_EQ(status.window.accepted_end, 11 * part);
  CHECK_EQ(held.view().ranges[0].begin.tlv.tlv_offset, old_begin.tlv.tlv_offset);
  CHECK_EQ(committed.clock.bootstrap_begin, prepared_clock.bootstrap_begin);
  CHECK_EQ(committed.clock.tlv.timeline_origin_us, prepared_clock.tlv.timeline_origin_us);
  uint8_t header[4];
  auto source = kirino_dvr_reader_source(committed.reader);
  const auto read = source.read(source.context, header, sizeof header);
  CHECK_EQ(read.status, KIRINO_OK);
  CHECK_EQ(read.physical_offset, committed.clock.bootstrap_begin);
  CHECK_EQ(header[0], 0x7f);
  KirinoDVRPlaybackSelection selection{};
  selection.scope = position;
  selection.has_video = true;
  KirinoDVREdgeResult edge{};
  CHECK_EQ(kirino_dvr_live_edge(dvr.d, &selection, &edge, nullptr), KIRINO_OK);
  CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
  CHECK(same_time(time_of(edge.edge), {9, 1, 0, true}));
  CHECK_EQ(kirino_dvr_complete_catch_up(dvr.d, &selection, time_of(edge.edge), {0, 1, 0, true},
                                        &edge, nullptr),
           KIRINO_OK);
  CHECK(edge.completed);
  CHECK_EQ(dvr.d->window.state, KIRINO_DVR_ROLLING);
  kirino_dvr_reader_release(committed.reader);
  kirino_dvr_snapshot_release(committed.snapshot);
}

Bytes video_mpu_with_audio(uint32_t mpu) {
  Bytes video, audio;
  mmt_fixture::descriptor(video, 0x8011, {0x00, 0x00});
  mmt_fixture::descriptor(video, 0x8010, {0, 0, 0, 0, 0, 'j', 'p', 'n'});
  mmt_fixture::timing_descriptors(video, mpu, 180000, 1, uint64_t(99 + mpu) << 32);
  mmt_fixture::descriptor(audio, 0x8011, {0x01, 0x10});
  mmt_fixture::descriptor(audio, 0x8014, {0xf3, 0x03, 0x01, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  mmt_fixture::timing_descriptors(audio, 1, 48000);
  Bytes body{0xfc, 2, 0x00, 0x65, 0x00, 0x00, 2};
  mmt_fixture::asset(body, 0xf300, "hev1", video);
  mmt_fixture::asset(body, 0xf310, "mp4a", audio);
  Bytes mpt{0x20, 8};
  mmt_fixture::append_u16(mpt, body.size());
  mpt.insert(mpt.end(), body.begin(), body.end());
  Bytes message{0, 0, 0};
  mmt_fixture::append_u32(message, 1 + mpt.size());
  message.push_back(0);
  message.insert(message.end(), mpt.begin(), mpt.end());
  auto bootstrap =
      mmt_evidence_fixture::compressed(1, 0x60, mmt_fixture::signalling_mmtp(mpu, 0, message));
  auto wire = mmt_live_fixture::valid_wire(mpu, uint64_t(99 + mpu) << 32, 1 + (mpu - 1) * 5, false);
  const auto first_size = 4 + (size_t(wire[2]) << 8 | wire[3]);
  wire.erase(wire.begin(), wire.begin() + ptrdiff_t(first_size));
  wire.insert(wire.begin(), bootstrap.begin(), bootstrap.end());
  CHECK_LE(wire.size() + 4, part);
  input_test::append(wire, input_test::tlv(0xff, Bytes(part - wire.size() - 4, 0xff)));
  return wire;
}

Bytes audio_fragment(uint8_t fragmentation, uint32_t sequence) {
  const auto audio = latm_fixture::loas(2);
  const auto middle = 3 + (audio.size() - 3) / 2;
  const Bytes piece = fragmentation == 1 ? Bytes(audio.begin() + 3, audio.begin() + middle)
                                         : Bytes(audio.begin() + middle, audio.end());
  auto wire = mmt_fixture::tlv_for_mmtp(
      1, mmt_fixture::mmtp_packet(0xf310, sequence, 100U << 16, fragmentation == 1,
                                  mmt_fixture::fragmented_mpu_payload(1, fragmentation, piece)));
  input_test::append(wire, input_test::tlv(0xff, Bytes(part - wire.size() - 4, 0xff)));
  return wire;
}

void fixed_window_discards_old_audio_completed_before_or_after_entry() {
  for (const bool complete_before_entry : {true, false}) {
    auto l = limits(4 * part, 16 * part);
    l.max_index_entries = 8;
    DVR dvr(l);
    uint64_t offset = 0;
    const auto feed = [&](const Bytes &wire) {
      dvr.feed(wire, offset);
      offset += wire.size();
    };
    feed(video_mpu_with_audio(1));
    feed(audio_fragment(1, 1));
    for (uint32_t mpu = 2; mpu <= 9; ++mpu)
      feed(video_mpu_with_audio(mpu));
    if (complete_before_entry)
      feed(audio_fragment(3, 2));
    Snapshot before(dvr.d);
    CHECK_EQ(before.view().range_count, 1u);
    KirinoDVRPlaybackSelection selection{};
    selection.scope = before.view().ranges[0].begin;
    selection.has_video = true;
    KirinoDVREdgeResult edge{};
    CHECK_EQ(kirino_dvr_live_edge(dvr.d, &selection, &edge, nullptr), KIRINO_OK);
    CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
    const auto position = edge.edge;
    CHECK(same_time(time_of(position), {7, 1, 0, true}));
    KirinoDVRPreparedEntry *entry = nullptr;
    KirinoDVREntryResult committed{};
    CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &position, &entry, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_entry_commit(entry, &committed, nullptr), KIRINO_OK);
    kirino_dvr_entry_release(entry);
    CHECK_EQ(committed.window.state, KIRINO_DVR_ACTIVE);
    CHECK_GT(committed.window.begin_offset, part);
    for (uint32_t mpu = 10; mpu <= 14; ++mpu)
      feed(video_mpu_with_audio(mpu));
    if (!complete_before_entry)
      feed(audio_fragment(3, 2));
    const auto status = dvr.status();
    if (status.window.state != KIRINO_DVR_ACTIVE)
      std::cerr << "tlv_dvr: old audio completed " << (complete_before_entry ? "before" : "after")
                << " entry, state=" << status.window.state << " reason=" << status.reason << '\n';
    CHECK_EQ(status.window.state, KIRINO_DVR_ACTIVE);
    CHECK_EQ(status.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(status.window.accepted_end, offset);
    CHECK_EQ(kirino_dvr_live_edge(dvr.d, &selection, &edge, nullptr), KIRINO_OK);
    CHECK_EQ(edge.reason, KIRINO_DVR_AVAILABLE);
    CHECK(same_time(time_of(edge.edge), {12, 1, 0, true}));
    feed(video_mpu_with_audio(15));
    const auto sealed = dvr.status();
    CHECK_EQ(sealed.window.state, KIRINO_DVR_SEALED);
    KirinoDVRHistoryEnd event{};
    CHECK(kirino_dvr_sealed_history_end(dvr.d, &event));
    CHECK_EQ(event.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
    CHECK_EQ(event.event_revision, sealed.last_history_end.event_revision);
    CHECK_EQ(event.detail.resource.kind, KIRINO_DVR_RESOURCE_INDEX);
    CHECK_EQ(sealed.last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
    CHECK(sealed.last_history_end.detail.has_resource);
    CHECK_EQ(sealed.last_history_end.detail.resource.kind, KIRINO_DVR_RESOURCE_INDEX);
    CHECK_EQ(sealed.last_history_end.detail.resource.unit, KIRINO_DVR_UNIT_COUNT);
    CHECK_EQ(sealed.last_history_end.detail.resource.used, 8u);
    CHECK_EQ(sealed.last_history_end.detail.resource.limit, 8u);
    CHECK_EQ(kirino_dvr_snapshot_view(committed.snapshot)->dvr_id, sealed.dvr_id);
    auto source = kirino_dvr_reader_source(committed.reader);
    uint8_t bytes[4096];
    KirinoReadResult tail{};
    uint64_t retained = 0;
    do {
      tail = source.read(source.context, bytes, sizeof bytes);
      retained += tail.count;
    } while (tail.status == KIRINO_OK);
    CHECK_GT(retained, 0u);
    CHECK_EQ(tail.status, KIRINO_END);
    CHECK_EQ(tail.physical_offset, sealed.window.accepted_end);
    kirino_dvr_reader_release(committed.reader);
    kirino_dvr_snapshot_release(committed.snapshot);
  }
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
  dvr.feed(second, uint64_t(first.size()) + damage.size());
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
  }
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
  CHECK_EQ(status.last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
  CHECK(status.last_history_end.detail.has_resource);
  CHECK_EQ(status.last_history_end.detail.resource.kind, KIRINO_DVR_RESOURCE_HISTORY);
  CHECK(!status.finished);
  dvr.feed(mmt_live_fixture::live_wire(1, 4), 3 * part);
  CHECK(!dvr.status().finished);
}

// Optional: a local BS 4K/8K capture. Absent fixtures are reported, not passed.
bool local_capture_restarts_with_a_new_parser(bool resolve_first_access = false,
                                              bool trim_history = false) {
  bool any = false;
  const auto names = trim_history ? std::vector<const char *>{"bs4k-hlg.mmts"}
                     : resolve_first_access
                         ? std::vector<const char *>{"bs4k-hlg.mmts", "bs8k-multichannel.mmts"}
                         : std::vector<const char *>{"bs4k-sdr.mmts", "bs8k-multichannel.mmts"};
  for (const char *name : names) {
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
    auto l = limits((trim_history ? 8ULL : 64ULL) * 1024 * 1024, 0);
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
    if (resolve_first_access)
      position = range.begin;
    else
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
    if (resolve_first_access) {
      KirinoDVRSourcePosition proof{};
      proof.reception_id = reception;
      proof.connection_revision = revision;
      proof.raw_observation = {kirino_source_identity_id(kirino_dvr_identity(dvr.d)), 1};
      proof.transport = KIRINO_DVR_TRANSPORT_TLV;
      proof.tlv_time = video->pts;
      proof.tlv_raw_offset = video->begin;
      proof.has_timeline_origin = reader.clock.tlv.has_timeline_origin;
      proof.timeline_origin_us = reader.clock.tlv.timeline_origin_us;
      KirinoDVRPositionResult resolved{};
      CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &proof, &resolved, nullptr), KIRINO_OK);
      std::cerr << "tlv_dvr first access: " << name << " physical=" << video->begin
                << " indexed_physical=" << range.begin.tlv.tlv_offset
                << " actual=" << video->pts.value << '/' << video->pts.timescale
                << " retained_begin=" << snapshot.view().retained_begin
                << " range_begin=" << range.begin.tlv.pts << '/' << range.begin.timescale
                << " resolve_reason=" << resolved.reason << '\n';
      CHECK_EQ(resolved.reason, KIRINO_DVR_AVAILABLE);
    }
  }
  if (!any)
    std::cerr << "tlv_dvr: local capture check not run\n";
  return any;
}
} // namespace

void check_fixed_window_tlv_index_capacity(uint32_t count, uint64_t index_bytes,
                                           uint64_t index_entries) {
  auto l = limits(8 * 1024 * 1024, 16 * 1024 * 1024);
  l.max_index_entries = index_entries;
  l.max_index_bytes = index_bytes;
  DVR dvr(l);
  const auto wire = mmt_live_fixture::live_wire(count + 1);
  dvr.feed(Bytes(wire.begin(), wire.begin() + 4 * part), 0, 65536);
  Snapshot initial(dvr.d);
  auto anchor = initial.view().ranges[0].begin;
  KirinoDVRPreparedEntry *entry = nullptr;
  KirinoDVREntryResult committed{};
  CHECK_EQ(kirino_dvr_entry_prepare(dvr.d, &anchor, &entry, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_entry_commit(entry, &committed, nullptr), KIRINO_OK);
  kirino_dvr_entry_release(entry);
  kirino_dvr_reader_release(committed.reader);
  kirino_dvr_snapshot_release(committed.snapshot);
  dvr.feed(Bytes(wire.begin() + 4 * part, wire.end()), 4 * part, 65536);
  const auto status = dvr.status();
  if (status.window.state != KIRINO_DVR_ACTIVE)
    std::cerr << "TLV index byte proof ended kind=" << status.last_history_end.kind
              << " resource=" << status.last_history_end.detail.resource.kind
              << " unit=" << status.last_history_end.detail.resource.unit
              << " used=" << status.last_history_end.detail.resource.used
              << " limit=" << status.last_history_end.detail.resource.limit << '\n';
  CHECK_EQ(status.window.state, KIRINO_DVR_ACTIVE);
  CHECK_EQ(status.limits.max_index_entries,
           index_entries == KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES ? 11915u : index_entries);
  CHECK_EQ(dvr.d->tlv_index()->points().size(), count);
  Snapshot saved(dvr.d);
  CHECK_EQ(saved.view().range_count, 1u);
  CHECK(same_time(time_of(saved.view().ranges[0].begin), {0, 1, 0, true}));
  CHECK(same_time(time_of(saved.view().ranges[0].end),
                  {(count - 1) * 180000LL + 1, 180000, 0, true}));
  for (auto n : {0u, count / 2, count - 1}) {
    const auto &point = dvr.d->tlv_index()->points()[n];
    auto proof = presented(dvr.d, point);
    KirinoDVRPositionResult resolved{};
    CHECK_EQ(kirino_dvr_resolve_source_position(dvr.d, &proof, &resolved, nullptr), KIRINO_OK);
    CHECK_EQ(resolved.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(resolved.position.tlv.tlv_offset, point.begin);
    CHECK(same_time(time_of(resolved.position), {int64_t(n), 1, 0, true}));
    KirinoDVRReaderResult reader{};
    CHECK_EQ(kirino_dvr_reader_create(dvr.d, &resolved.position, &reader, nullptr), KIRINO_OK);
    CHECK_EQ(reader.reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(reader.clock.bootstrap_begin, n * part);
    uint8_t bytes[4]{};
    auto source = kirino_dvr_reader_source(reader.reader);
    const auto read = source.read(reader.reader, bytes, sizeof bytes);
    CHECK_EQ(read.status, KIRINO_OK);
    CHECK_EQ(read.count, sizeof bytes);
    CHECK(std::equal(std::begin(bytes), std::end(bytes), wire.begin() + n * part));
    kirino_dvr_reader_release(reader.reader);
  }
}

int main(int argc, char **argv) {
  try {
    if (argc > 1 && std::string_view(argv[1]) == "--local-first-access-trimmed")
      return local_capture_restarts_with_a_new_parser(true, true) ? 0 : 77;
    if (argc > 1 && std::string_view(argv[1]) == "--local-first-access")
      return local_capture_restarts_with_a_new_parser(true) ? 0 : 77;
    if (argc > 1 && std::string_view(argv[1]) == "--local")
      return local_capture_restarts_with_a_new_parser() ? 0 : 77;
    check_fixed_window_tlv_index_capacity(9000, 2 * 1024 * 1024,
                                          KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES);
    check_fixed_window_tlv_index_capacity(5000, 1024 * 1024, 32768);
    identifies_tlv_and_retains_original_aligned_bytes();
    reader_restart_is_reproduced_by_a_new_parser();
    reader_rejects_a_foreign_ts_binding_and_ts_rejects_tlv();
    past_window_wraps_and_evicts_slow_readers();
    lost_bootstrap_is_not_playable();
    first_access_position_accepts_only_same_acquisition_rounding();
    presented_position_enters_seals_and_returns_to_live();
    catch_up_at_the_edge_returns_to_rolling();
    fixed_window_releases_older_index_capacity_for_catch_up();
    fixed_window_discards_old_audio_completed_before_or_after_entry();
    restart_bound_starts_a_new_history_and_rejects_old_positions();
    resumed_capture_keeps_history_and_drops_partial_tlv();
    damaged_bytes_start_a_new_timeline();
    disabled_history_and_ts_jobs_are_explicit();
    parser_budget_failure_keeps_status_and_capture();
    std::cerr << "tlv_dvr: 17 passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
