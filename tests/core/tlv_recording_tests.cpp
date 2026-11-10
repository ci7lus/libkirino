// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "dvr/export_job.hpp"
#include "dvr/recording_job.hpp"
#include "dvr/tlv_index.hpp"
#include "input/input_internal.hpp"
#include "kirino/demux.h"
#include "kirino/dvr.h"
#include "mmt_live_fixture.hpp"
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string_view>
#include <unistd.h>

namespace {
using Bytes = std::vector<uint8_t>;
using kirino::dvr::TLVIndex;
constexpr size_t part = 1024;
constexpr KirinoSourceID raw_source{901};

KirinoDVRLimits limits(uint64_t past, uint64_t queue = 1024 * 1024) {
  KirinoDVRLimits l{};
  l.max_past_bytes = past;
  l.max_total_bytes = past + TLVIndex::parse_bytes + 16 * 1024 * 1024;
  l.max_index_bytes = 1024 * 1024;
  l.max_index_entries = 256;
  l.max_bootstrap_bytes = 65536;
  l.max_snapshot_bytes = 65536;
  l.max_readers = 4;
  l.max_reader_bytes = 65536;
  l.max_jobs = 4;
  l.max_export_pin_bytes = 1024 * 1024;
  l.max_writer_queue_bytes = queue;
  return l;
}

struct DVR {
  KirinoDVR *d = nullptr;
  uint64_t offset = 0;

  explicit DVR(KirinoDVRLimits l) {
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_dvr_bind_source(d, raw_source, 3, 4, nullptr), KIRINO_OK);
  }

  ~DVR() { kirino_dvr_release(d); }

  void feed(const Bytes &bytes, size_t chunk = 97) {
    for (size_t at = 0; at < bytes.size(); at += chunk) {
      const auto n = std::min(chunk, bytes.size() - at);
      CHECK_EQ(kirino_dvr_feed(d, bytes.data() + at, n, offset, nullptr), KIRINO_OK);
      offset += n;
    }
  }
};

struct Snapshot {
  KirinoDVRSnapshot *s = nullptr;

  explicit Snapshot(KirinoDVR *d) { CHECK_EQ(kirino_dvr_snapshot(d, &s, nullptr), KIRINO_OK); }

  ~Snapshot() { kirino_dvr_snapshot_release(s); }

  KirinoDVRPosition at(int64_t milliseconds) const {
    KirinoDVRPosition p{};
    CHECK_EQ(kirino_dvr_position(s, 0, {milliseconds, 1000, 0, true}, &p, nullptr), KIRINO_OK);
    return p;
  }
};

struct Directory {
  std::filesystem::path path;

  Directory() {
    char name[] = "/tmp/kirino-tlv-recording-XXXXXX";
    CHECK(mkdtemp(name));
    path = name;
  }

  ~Directory() {
    std::error_code e;
    std::filesystem::remove_all(path, e);
  }

  std::string file() const { return (path / "saved.mmts").string(); }
};

Bytes contents(const std::string &file) {
  std::ifstream in(file, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(in), {});
}

struct Sample {
  KirinoTime pts;
  Bytes payload;
};

std::vector<Sample> demuxed(const Bytes &bytes) {
  input_test::Source source(bytes);
  auto callbacks = source.callbacks();
  KirinoInput *input = nullptr;
  KirinoInputConfig ic{};
  ic.wait_for_mmt_context = true;
  ic.max_probe_bytes = ic.max_retained_bytes = size_t(32) << 20;
  ic.max_probe_reads = UINT64_MAX;
  ic.max_probe_milliseconds = 60000;
  CHECK_EQ(kirino_input_create(&callbacks, &ic, &input), KIRINO_OK);
  KirinoDemuxConfig config{};
  config.input = input;
  config.max_prepare_bytes = config.max_recovery_bytes = uint64_t(64) << 20;
  config.max_prepare_milliseconds = config.max_recovery_milliseconds = 60000;
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open(&callbacks, &config, &demux), KIRINO_OK);
  std::vector<Sample> out;
  for (;;) {
    KirinoPacket *packet = nullptr;
    if (kirino_demux_next(demux, &packet) != KIRINO_OK)
      break;
    const auto &v = *kirino_packet_view(packet);
    out.push_back({v.pts, Bytes(v.payload, v.payload + v.payload_size)});
    kirino_packet_release(packet);
  }
  kirino_demux_destroy(demux);
  kirino_input_release(input);
  return out;
}

const KirinoTSWriteResultView *drain(KirinoTSWriteJob *job, KirinoTSWriteResult *&result) {
  for (;;) {
    const auto status = kirino_ts_write_job_step(job, nullptr);
    if (status == KIRINO_END)
      break;
    CHECK(status == KIRINO_OK || status == KIRINO_AGAIN);
    if (status == KIRINO_AGAIN)
      CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  }
  CHECK_EQ(kirino_ts_write_job_result(job, &result, nullptr), KIRINO_OK);
  return kirino_ts_write_result_view(result);
}

void step_until_idle(KirinoTSWriteJob *job) {
  for (;;) {
    const auto status = kirino_ts_write_job_step(job, nullptr);
    CHECK(status == KIRINO_OK || status == KIRINO_AGAIN);
    if (status == KIRINO_AGAIN)
      return;
  }
}

void export_saves_original_tlv_from_the_bootstrap() {
  const auto wire = mmt_live_fixture::live_wire(6);
  const auto original = demuxed(wire);
  DVR dvr(limits(64 * 1024));
  dvr.feed(wire);
  Snapshot snapshot(dvr.d);
  KirinoDVRRange range{snapshot.at(2000), snapshot.at(4000)};
  Directory directory;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(
      kirino_dvr_export_create(dvr.d, &range, directory.file().c_str(), nullptr, &job, nullptr),
      KIRINO_OK);
  KirinoTSWriteResult *result = nullptr;
  const auto *view = drain(job, result);
  CHECK_EQ(view->end, KIRINO_TS_COMPLETED);
  CHECK_EQ(view->transport, KIRINO_DVR_TRANSPORT_TLV);
  CHECK(!view->partial_file);
  CHECK_EQ(view->begin_offset, 2 * part);
  CHECK_EQ(view->complete_packet_bytes, view->file_size);
  CHECK(view->has_actual_range);
  CHECK_EQ(view->saved_range_count, 1u);
  const auto saved = contents(directory.file());
  CHECK_EQ(saved.size(), view->file_size);
  CHECK(std::equal(saved.begin(), saved.end(), wire.begin() + 2 * part));
  const auto replayed = demuxed(saved);
  CHECK_GT(replayed.size(), 1u);
  CHECK_LE(replayed.size(), original.size() - 2);
  for (size_t i = 0; i < replayed.size(); ++i)
    CHECK(replayed[i].payload == original[i + 2].payload);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void recording_extends_to_the_bootstrap_before_its_position() {
  const auto wire = mmt_live_fixture::live_wire(6);
  const Bytes head(wire.begin(), wire.begin() + 3 * part),
      tail(wire.begin() + 3 * part, wire.end());
  DVR dvr(limits(64 * 1024));
  dvr.feed(head);
  Snapshot snapshot(dvr.d);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_POSITION, snapshot.at(1000)};
  Directory directory;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(
      kirino_dvr_record_create(dvr.d, &start, directory.file().c_str(), nullptr, &job, nullptr),
      KIRINO_OK);
  step_until_idle(job);
  dvr.feed(tail);
  step_until_idle(job);
  KirinoTSWriteResult *result = nullptr;
  const auto *view = drain(job, result);
  CHECK_EQ(view->end, KIRINO_TS_FINISHED);
  CHECK(!view->live_edge);
  CHECK_EQ(view->begin_offset, part);
  CHECK_EQ(view->complete_packet_bytes, wire.size() - part);
  CHECK(contents(directory.file()) == Bytes(wire.begin() + part, wire.end()));
  CHECK_GT(demuxed(contents(directory.file())).size(), 3u);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

void recording_without_history_and_before_identification() {
  const auto wire = mmt_live_fixture::live_wire(4);
  for (bool identified : {true, false}) {
    DVR dvr(limits(0));
    const size_t skip = identified ? 2 * part : 0;
    if (identified)
      dvr.feed(Bytes(wire.begin(), wire.begin() + skip));
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    Directory directory;
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(
        kirino_dvr_record_create(dvr.d, &start, directory.file().c_str(), nullptr, &job, nullptr),
        KIRINO_OK);
    step_until_idle(job);
    dvr.feed(Bytes(wire.begin() + skip, wire.end()));
    step_until_idle(job);
    KirinoTSWriteResult *result = nullptr;
    const auto *view = drain(job, result);
    CHECK_EQ(view->end, KIRINO_TS_FINISHED);
    CHECK_EQ(view->transport, KIRINO_DVR_TRANSPORT_TLV);
    CHECK(view->live_edge);
    CHECK(contents(directory.file()) == Bytes(wire.begin() + skip, wire.end()));
    kirino_ts_write_result_release(result);
    kirino_ts_write_job_release(job);
  }
}

struct Faults {
  int mode, writes = 0;

  kirino::dvr::FileOps ops() {
    return {this,
            [](void *, const char *p, int flags, mode_t mode) { return ::open(p, flags, mode); },
            [](void *c, int fd, const void *p, size_t n) -> ssize_t {
              auto &f = *static_cast<Faults *>(c);
              if (f.mode == 1 && ++f.writes == 2) {
                errno = ENOSPC;
                return -1;
              }
              return ::write(fd, p, f.mode == 1 ? std::min(n, size_t(300)) : n);
            },
            [](void *c, FILE *file) {
              auto r = std::fflush(file);
              if (static_cast<Faults *>(c)->mode == 2) {
                errno = EIO;
                return -1;
              }
              return r;
            },
            [](void *c, FILE *file) {
              auto r = std::fclose(file);
              if (static_cast<Faults *>(c)->mode == 3) {
                errno = EIO;
                return -1;
              }
              return r;
            },
            [](void *c, int fd) {
              if (static_cast<Faults *>(c)->mode == 4) {
                errno = EIO;
                return -1;
              }
              return ::fsync(fd);
            }};
  }
};

void write_failures_end_on_whole_packets_and_leave_capture_running() {
  const auto wire = mmt_live_fixture::live_wire(6);
  for (int mode = 1; mode <= 4; ++mode) {
    DVR dvr(limits(64 * 1024));
    dvr.feed(wire);
    Snapshot snapshot(dvr.d);
    KirinoDVRRange range{snapshot.at(1000), snapshot.at(4000)};
    Directory directory;
    Faults fault{mode};
    KirinoTSWriteOptions options{mode == 4};
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(kirino::dvr::export_create(dvr.d, &range, directory.file().c_str(), &options,
                                        fault.ops(), &job, nullptr),
             KIRINO_OK);
    KirinoTSWriteResult *result = nullptr;
    const auto *view = drain(job, result);
    const auto expected = mode == 1   ? KIRINO_TS_WRITE_FAILED
                          : mode == 2 ? KIRINO_TS_FLUSH_FAILED
                          : mode == 3 ? KIRINO_TS_CLOSE_FAILED
                                      : KIRINO_TS_STORAGE_SYNC_FAILED;
    CHECK_EQ(view->end, expected);
    CHECK(view->partial_file);
    CHECK_LE(view->complete_packet_bytes, view->file_size);
    if (mode == 1) {
      CHECK(view->complete_packet_bytes < view->file_size);
      CHECK(view->complete_packet_bytes == 0 || wire[part + view->complete_packet_bytes] == 0x7f);
    }
    dvr.feed(mmt_live_fixture::live_wire(1, 7));
    kirino_ts_write_result_release(result);
    kirino_ts_write_job_release(job);
  }
}

void cancel_and_a_lost_connection_are_reported() {
  const auto wire = mmt_live_fixture::live_wire(3);
  {
    DVR dvr(limits(64 * 1024));
    dvr.feed(wire);
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    Directory directory;
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(
        kirino_dvr_record_create(dvr.d, &start, directory.file().c_str(), nullptr, &job, nullptr),
        KIRINO_OK);
    kirino_ts_write_job_cancel(job);
    KirinoTSWriteResult *result = nullptr;
    const auto *view = drain(job, result);
    CHECK_EQ(view->end, KIRINO_TS_CANCELLED);
    kirino_ts_write_result_release(result);
    kirino_ts_write_job_release(job);
  }
  DVR dvr(limits(64 * 1024));
  dvr.feed(wire);
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  Directory directory;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(
      kirino_dvr_record_create(dvr.d, &start, directory.file().c_str(), nullptr, &job, nullptr),
      KIRINO_OK);
  step_until_idle(job);
  dvr.d->tlv_gap(dvr.offset);
  dvr.feed(mmt_live_fixture::live_wire(3, 4));
  step_until_idle(job);
  KirinoTSWriteResult *result = nullptr;
  const auto *view = drain(job, result);
  CHECK_EQ(view->end, KIRINO_TS_FINISHED);
  CHECK_EQ(view->saved_range_count, 2u);
  CHECK(!view->has_actual_range || view->saved_range_count == 1);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
}

// A range of a real recording, saved and opened by a new parser, carries the
// samples that recording's own parser sees.
void local_recording_round_trips(const char *fixtures) {
  for (const char *name : {"bs4k-sdr.mmts", "bs8k-multichannel.mmts"}) {
    const auto path = std::filesystem::path(fixtures) / name;
    if (!std::filesystem::exists(path)) {
      std::cerr << "SKIP " << name << '\n';
      continue;
    }
    Bytes wire(size_t(96) << 20);
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char *>(wire.data()), std::streamsize(wire.size()));
    wire.resize(size_t(in.gcount()));
    auto l = limits(uint64_t(128) << 20);
    l.max_export_pin_bytes = uint64_t(128) << 20;
    l.max_total_bytes += uint64_t(64) << 20;
    l.max_index_entries = 65536;
    l.max_index_bytes = 16 * 1024 * 1024;
    DVR dvr(l);
    dvr.feed(wire, 1 << 20);
    Snapshot snapshot(dvr.d);
    const auto &view = *kirino_dvr_snapshot_view(snapshot.s);
    CHECK(view.range_count > 0);
    const auto first = view.ranges[0];
    const auto scale = first.begin.timescale;
    const auto begin = first.begin.tlv.pts * 1000 / scale, end = first.end.tlv.pts * 1000 / scale;
    CHECK_GT(end, begin + 2000);
    KirinoDVRRange range{snapshot.at(begin + 1000), snapshot.at(end - 500)};
    Directory directory;
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(
        kirino_dvr_export_create(dvr.d, &range, directory.file().c_str(), nullptr, &job, nullptr),
        KIRINO_OK);
    KirinoTSWriteResult *result = nullptr;
    const auto *saved = drain(job, result);
    CHECK_EQ(saved->end, KIRINO_TS_COMPLETED);
    CHECK_EQ(saved->complete_packet_bytes, saved->file_size);
    CHECK(saved->has_actual_range);
    std::set<Bytes> known;
    for (auto &sample : demuxed(wire))
      known.insert(std::move(sample.payload));
    const auto replayed = demuxed(contents(directory.file()));
    CHECK_GT(replayed.size(), 10u);
    // The range ends on one track's unit, so another track's last unit can be cut.
    for (size_t i = 0; i + 4 < replayed.size(); ++i)
      CHECK(known.contains(replayed[i].payload));
    std::cerr << name << ": " << saved->file_size << " bytes, " << replayed.size() << " samples\n";
    kirino_ts_write_result_release(result);
    kirino_ts_write_job_release(job);
  }
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc > 2 && std::string_view(argv[1]) == "--local") {
      local_recording_round_trips(argv[2]);
      return 0;
    }
    export_saves_original_tlv_from_the_bootstrap();
    recording_extends_to_the_bootstrap_before_its_position();
    recording_without_history_and_before_identification();
    write_failures_end_on_whole_packets_and_leave_capture_running();
    cancel_and_a_lost_connection_are_reported();
    std::cerr << "tlv_recording: 5 passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
