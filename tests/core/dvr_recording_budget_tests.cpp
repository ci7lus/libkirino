// SPDX-License-Identifier: MPL-2.0
#include "dvr/limits.hpp"
#include "dvr/recording_job.hpp"
#include "dvr_writer_fixture.hpp"
#include "mmt_live_fixture.hpp"
#include <iostream>
#include <string_view>
using namespace dvr_test;

namespace {
Bytes tlv_packets(size_t count) {
  Bytes out;
  for (size_t n = 0; n < count; ++n) {
    out.insert(out.end(), {0x7f, 0xff, 3, 0xfc});
    out.insert(out.end(), 1020, uint8_t(n));
  }
  return out;
}

Bytes ts_packets() {
  Bytes bytes;
  for (unsigned n = 0; n < 64; ++n) {
    auto p = packet(0x1fff, uint8_t(n));
    bytes.insert(bytes.end(), p.begin(), p.end());
  }
  return bytes;
}

KirinoDVRLimits tight_limits(bool tlv) {
  auto l = write_limits();
  l.max_past_bytes = 1024 * 1024;
  l.max_future_bytes = 0;
  l.max_index_bytes = 262144;
  l.max_index_entries = 32;
  l.max_total_bytes = (tlv ? kirino::dvr::TLVIndex::parse_bytes : 0) + 1024 * 1024;
  return l;
}

void history_capacity_keeps_live_edge(bool tlv) {
  auto l = tight_limits(tlv);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
  auto bytes = tlv ? tlv_packets(8) : ts_packets();
  uint64_t raw = 0;
  for (unsigned n = 0; n < 1024 && d->window.state != KIRINO_DVR_SEALED; ++n) {
    CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw, nullptr), KIRINO_OK);
    raw += bytes.size();
  }
  CHECK_EQ(d->window.state, KIRINO_DVR_SEALED);
  CHECK_EQ(d->last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
  CHECK_EQ(d->last_history_end.detail.resource.kind, KIRINO_DVR_RESOURCE_HISTORY);
  CHECK_EQ(d->last_history_end.detail.resource.limit,
           l.max_total_bytes - kirino::dvr::budget_layout(l).live_bytes);
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  KirinoDVRFailureDetail detail{};
  auto status = kirino_dvr_record_create(d, &start, dir.file().c_str(), nullptr, &job, &detail);
  std::cerr << (tlv ? "TLV" : "TS") << " sealed history: record status=" << status
            << " expected=" << KIRINO_OK << " resource=" << detail.resource.kind
            << " used=" << detail.resource.used << " limit=" << detail.resource.limit << '\n';
  CHECK_EQ(status, KIRINO_OK);
  CHECK_EQ(job->receipts.capacity(), 0u);
  CHECK_EQ(job->tlv_receipts.capacity(), 0u);
  CHECK_EQ(job->pages.capacity(), 0u);
  CHECK_EQ(job->scratch.capacity(), 0u);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), bytes);
  CHECK(!d->finished);
  CHECK_EQ(d->reception_id, 3u);
  CHECK_EQ(d->connection_revision, 4u);
  CHECK_LE(d->budget->peak(), l.max_total_bytes);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_dvr_release(d);
}

void history_seals_during_recording(bool tlv) {
  auto l = tight_limits(tlv);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_bind_source(d, {901}, 3, 4, nullptr), KIRINO_OK);
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  const auto bytes = tlv ? tlv_packets(8) : ts_packets();
  Bytes expected;
  uint64_t raw = 0;
  unsigned sealed = 0;
  for (unsigned n = 0; n < 1024 && sealed < 4; ++n) {
    CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw, nullptr), KIRINO_OK);
    raw += bytes.size();
    expected.insert(expected.end(), bytes.begin(), bytes.end());
    while (kirino_ts_write_job_step(job, nullptr) == KIRINO_OK) {
    }
    if (d->window.state == KIRINO_DVR_SEALED)
      ++sealed;
  }
  CHECK_EQ(sealed, 4u);
  CHECK(!d->finished);
  CHECK_EQ(d->last_history_end.kind, KIRINO_DVR_HISTORY_CAPACITY_LIMIT);
  CHECK_EQ(d->reception_id, 3u);
  CHECK_EQ(d->connection_revision, 4u);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(kirino_ts_write_result_view(result)->end, KIRINO_TS_FINISHED);
  CHECK_EQ(read_file(dir.file()), expected);
  CHECK_LE(d->budget->peak(), l.max_total_bytes);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_release(d);
}

void mmt_parser_failure_only_seals_history() {
  auto l = write_limits();
  l.max_total_bytes = 2 * 1024 * 1024;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  auto bytes = tlv_packets(8);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(d->window.state, KIRINO_DVR_SEALED);
  CHECK(!d->tlv_index());
  CHECK(d->tlv_framer);
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), bytes.size(), nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), bytes);
  CHECK_LE(d->budget->peak(), l.max_total_bytes);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_dvr_release(d);
}

void retained_terminal_result_does_not_hold_transient(bool cancel, bool tlv) {
  auto l = write_limits();
  l.max_past_bytes = 0;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &l.max_total_bytes, nullptr), KIRINO_OK);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  Directory first, second;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, first.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  auto bytes = tlv ? tlv_packets(8) : ts_packets();
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_step(job, nullptr), KIRINO_OK);
  const auto before = d->budget->used();
  if (cancel)
    kirino_ts_write_job_cancel(job);
  else
    CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  auto view = *kirino_ts_write_result_view(result);
  const auto ranges = result->saved_ranges;
  CHECK(d->budget->used() < before);
  CHECK(job->control->recording->bytes.empty());
  CHECK(job->control->recording->intervals.empty());
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_END);
  KirinoTSWriteJob *next = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, second.file().c_str(), nullptr, &next, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), bytes.size(), nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(next, nullptr), KIRINO_OK);
  auto next_result = drain(next);
  CHECK_EQ(read_file(second.file()), bytes);
  CHECK_EQ(result->view.end, view.end);
  CHECK_EQ(result->view.complete_packet_bytes, view.complete_packet_bytes);
  CHECK_EQ(result->saved_ranges.size(), ranges.size());
  for (size_t n = 0; n < ranges.size(); ++n) {
    CHECK_EQ(result->saved_ranges[n].begin_offset, ranges[n].begin_offset);
    CHECK_EQ(result->saved_ranges[n].end_offset, ranges[n].end_offset);
  }
  CHECK_LE(d->budget->peak(), l.max_total_bytes);
  kirino_ts_write_job_release(next);
  kirino_ts_write_result_release(next_result);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_dvr_release(d);
}

void tlv_bootstrap_pin_limit_falls_back_only_at_live_edge() {
  auto l = write_limits();
  l.max_export_pin_bytes = 0;
  l.max_past_bytes = 65536;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &l.max_total_bytes, nullptr), KIRINO_OK);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  auto wire = mmt_live_fixture::live_wire(6);
  CHECK_EQ(kirino_dvr_feed(d, wire.data(), wire.size(), 0, nullptr), KIRINO_OK);
  CHECK(d->tlv_index());
  auto anchor = d->tlv_index()->latest_access_point(d->read_begin(), d->read_end());
  CHECK(anchor);
  Directory first, second;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_POSITION, d->tlv_index()->position(*anchor)};
  KirinoTSWriteJob *job = nullptr;
  KirinoDVRFailureDetail detail{};
  const auto before = d->budget->used();
  CHECK_EQ(kirino_dvr_record_create(d, &start, first.file().c_str(), nullptr, &job, &detail),
           KIRINO_LIMIT);
  CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_EXPORT_PIN);
  CHECK(!job);
  CHECK(d->jobs.empty());
  CHECK_EQ(d->budget->used(), before);
  CHECK(!std::filesystem::exists(first.file()));
  start.kind = KIRINO_DVR_RECORD_LIVE_EDGE;
  CHECK_EQ(kirino_dvr_record_create(d, &start, second.file().c_str(), nullptr, &job, &detail),
           KIRINO_OK);
  CHECK_EQ(job->result->view.begin_offset, d->received_end);
  CHECK_EQ(job->tlv_receipts.capacity(), 0u);
  CHECK_EQ(job->receipts.capacity(), 0u);
  CHECK_EQ(job->pages.capacity(), 0u);
  CHECK_EQ(d->jobs.size(), 1u);
  CHECK_EQ(d->export_pins->used(), 0u);
  auto bytes = tlv_packets(8);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), wire.size(), nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(second.file()), bytes);
  CHECK_EQ(result->view.bootstrap_reason, KIRINO_DVR_INSUFFICIENT_BOOTSTRAP);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_dvr_release(d);
}

void live_edge_does_not_copy_ts_index_receipts() {
  Archive a;
  CHECK_GT(a.handle->ts_index()->points().size(), 0u);
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(a.handle, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(job->receipts.capacity(), 0u);
  CHECK_EQ(job->tlv_receipts.capacity(), 0u);
  CHECK_EQ(job->pages.capacity(), 0u);
  CHECK_EQ(job->scratch.capacity(), 0u);
  kirino_ts_write_job_cancel(job);
  auto result = drain(job);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
}

void recommended_covers_full_history_and_restart(bool tlv) {
  auto l = write_limits();
  l.max_past_bytes = 188 * 128;
  l.max_future_bytes = 188 * 192;
  l.max_export_pin_bytes = 0;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &l.max_total_bytes, nullptr), KIRINO_OK);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  auto root = d->budget;
  const auto bytes = tlv ? tlv_packets(8) : ts_packets();
  uint64_t raw = 0;
  auto fill = [&] {
    for (unsigned n = 0; n < 32; ++n) {
      CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw, nullptr), KIRINO_OK);
      raw += bytes.size();
    }
    CHECK_EQ(d->window.state, KIRINO_DVR_ROLLING);
    CHECK_EQ(d->store->end() - d->store->begin(), d->store->capacity_bytes());
    CHECK_EQ(d->store->capacity_bytes(), l.max_past_bytes + l.max_future_bytes);
  };
  fill();
  Directory first, second;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, first.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw, nullptr), KIRINO_OK);
  raw += bytes.size();
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  const auto saved = result->view.complete_packet_bytes;
  CHECK_EQ(kirino_dvr_clear(d, true, nullptr), KIRINO_OK);
  CHECK_EQ(d->budget, root);
  fill();
  CHECK_EQ(kirino_dvr_finish(d, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_restart_bound(d, {901}, 3, 4, nullptr), KIRINO_OK);
  CHECK_EQ(d->budget, root);
  fill();
  KirinoTSWriteJob *next = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, second.file().c_str(), nullptr, &next, nullptr),
           KIRINO_OK);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), raw, nullptr), KIRINO_OK);
  raw += bytes.size();
  CHECK_EQ(kirino_ts_write_job_finish(next, nullptr), KIRINO_OK);
  auto next_result = drain(next);
  CHECK_EQ(result->view.complete_packet_bytes, saved);
  CHECK_EQ(read_file(second.file()), bytes);
  CHECK_LE(root->peak(), l.max_total_bytes);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(next);
  kirino_ts_write_result_release(next_result);
  kirino_dvr_release(d);
}

void disabled_history_feed_and_record_share_framing(bool tlv) {
  auto l = write_limits();
  l.max_past_bytes = 0;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &l.max_total_bytes, nullptr), KIRINO_OK);
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, nullptr), KIRINO_OK);
  CHECK_EQ(d->budget->used(), 0u);
  auto bytes = tlv ? tlv_packets(8) : ts_packets();
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK(d->transport_identified);
  CHECK_EQ(d->transport, tlv ? KIRINO_DVR_TRANSPORT_TLV : KIRINO_DVR_TRANSPORT_TS);
  CHECK_EQ(d->budget->used(), kirino::dvr::budget_layout(l).framing_bytes);
  auto framing = d->control;
  Directory dir;
  KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_record_create(d, &start, dir.file().c_str(), nullptr, &job, nullptr),
           KIRINO_OK);
  CHECK_EQ(d->control, framing);
  CHECK_EQ(kirino_dvr_feed(d, bytes.data(), bytes.size(), bytes.size(), nullptr), KIRINO_OK);
  CHECK_EQ(kirino_ts_write_job_finish(job, nullptr), KIRINO_OK);
  auto result = drain(job);
  CHECK_EQ(read_file(dir.file()), bytes);
  CHECK_LE(d->budget->peak(), l.max_total_bytes);
  kirino_ts_write_job_release(job);
  kirino_ts_write_result_release(result);
  kirino_dvr_release(d);
}

void all_disabled_recommendation_is_a_valid_explicit_cap() {
  KirinoDVRLimits l{};
  l.max_total_bytes = 123;
  uint64_t recommended = 0;
  KirinoDVRFailureDetail detail{};
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &recommended, &detail), KIRINO_OK);
  l.max_total_bytes = recommended;
  KirinoDVR *d = nullptr;
  auto status = kirino_dvr_create(nullptr, &l, &d, &detail);
  std::cerr << "all-disabled recommended=" << recommended << " create status=" << status
            << " expected=" << KIRINO_OK << '\n';
  CHECK_EQ(status, KIRINO_OK);
  CHECK_GT(recommended, 0u);
  CHECK_EQ(d->limits.max_total_bytes, recommended);
  CHECK_EQ(d->budget->used(), 0u);
  kirino_dvr_release(d);
}

void recommended_and_validation_contract() {
  auto l = write_limits();
  uint64_t recommended = 0, other = 0;
  KirinoDVRFailureDetail detail{};
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &recommended, &detail), KIRINO_OK);
  l.max_total_bytes = 0;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &other, &detail), KIRINO_OK);
  CHECK_EQ(recommended, other);
  l.max_total_bytes = UINT64_MAX;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &other, &detail), KIRINO_OK);
  CHECK_EQ(recommended, other);
  other = 1;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(nullptr, &other, &detail), KIRINO_INVALID_DATA);
  CHECK_EQ(other, 0u);
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, nullptr, &detail), KIRINO_INVALID_DATA);
  for (auto member : {&KirinoDVRLimits::max_past_bytes, &KirinoDVRLimits::max_future_bytes,
                      &KirinoDVRLimits::max_index_bytes, &KirinoDVRLimits::max_writer_queue_bytes,
                      &KirinoDVRLimits::max_snapshot_bytes, &KirinoDVRLimits::max_reader_bytes,
                      &KirinoDVRLimits::max_export_pin_bytes}) {
    auto invalid = write_limits();
    invalid.*member = UINT64_MAX;
    other = 1;
    CHECK_EQ(kirino_dvr_recommended_total_bytes(&invalid, &other, &detail), KIRINO_INVALID_DATA);
    CHECK_EQ(other, 0u);
  }
  l = write_limits();
  l.max_index_entries = KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &other, &detail), KIRINO_OK);
  CHECK_EQ(kirino::dvr::budget_layout(l).limits.max_index_entries,
           kirino::dvr::resolve_limits(l).max_index_entries);
  l.max_index_entries = 0;
  CHECK_EQ(kirino_dvr_recommended_total_bytes(&l, &other, &detail), KIRINO_INVALID_DATA);
  l = write_limits();
  l.max_past_bytes = 0;
  l.max_future_bytes = 188 * 64;
  auto zero = kirino::dvr::budget_layout(l);
  CHECK_EQ(zero.history_capacity, 0u);
  CHECK_GT(zero.live_bytes, zero.framing_bytes);
  for (auto queue : {uint64_t(0), uint64_t(187)}) {
    l = write_limits();
    l.max_past_bytes = 0;
    l.max_writer_queue_bytes = queue;
    CHECK_EQ(kirino::dvr::budget_layout(l).live_bytes, 0u);
    KirinoDVR *d = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, &detail), KIRINO_OK);
    Directory dir;
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(kirino_dvr_record_create(d, &start, dir.file().c_str(), nullptr, &job, &detail),
             KIRINO_LIMIT);
    CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_WRITER_QUEUE);
    kirino_dvr_release(d);
  }
  l = write_limits();
  l.max_jobs = 0;
  CHECK_EQ(kirino::dvr::budget_layout(l).live_bytes, 0u);
  {
    KirinoDVR *disabled = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &disabled, &detail), KIRINO_OK);
    Directory dir;
    KirinoDVRRecordingStart start{KIRINO_DVR_RECORD_LIVE_EDGE, {}};
    KirinoTSWriteJob *job = nullptr;
    CHECK_EQ(kirino_dvr_record_create(disabled, &start, dir.file().c_str(), nullptr, &job, &detail),
             KIRINO_LIMIT);
    CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_JOB_COUNT);
    kirino_dvr_release(disabled);
    l.max_past_bytes = 0;
    l.max_total_bytes = kirino::dvr::budget_layout(l).framing_bytes - 1;
    CHECK_EQ(kirino_dvr_create(nullptr, &l, &disabled, &detail), KIRINO_OK);
    auto bytes = ts_packets();
    CHECK_EQ(kirino_dvr_feed(disabled, bytes.data(), bytes.size(), 0, &detail), KIRINO_LIMIT);
    CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_TOTAL);
    CHECK_EQ(detail.resource.limit, l.max_total_bytes);
    CHECK_EQ(disabled->budget->used(), 0u);
    CHECK_EQ(disabled->prefix.capacity(), 0u);
    kirino_dvr_release(disabled);
  }
  l = write_limits();
  l.max_total_bytes = 2 * 1024 * 1024;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, &detail), KIRINO_OK);
  CHECK_EQ(d->limits.max_total_bytes, l.max_total_bytes);
  kirino_dvr_release(d);
  l.max_total_bytes = kirino::dvr::budget_layout(l).live_bytes - 1;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, &detail), KIRINO_LIMIT);
  CHECK(!d);
  CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_TOTAL);
  CHECK_EQ(detail.resource.limit, l.max_total_bytes);
  l.max_total_bytes =
      kirino::dvr::budget_layout(l).live_bytes + kirino::dvr::budget_layout(l).framing_bytes;
  CHECK_EQ(kirino_dvr_create(nullptr, &l, &d, &detail), KIRINO_LIMIT);
  CHECK(!d);
  CHECK_EQ(detail.resource.kind, KIRINO_DVR_RESOURCE_HISTORY);
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc > 1 && std::string_view(argv[1]) == "layouts") {
      for (auto [past, future] : {std::pair<uint64_t, uint64_t>{256 * 1024 * 1024, 0},
                                  {256 * 1024 * 1024, 128 * 1024 * 1024},
                                  {0, 0}}) {
        auto l = write_limits();
        l.max_past_bytes = past;
        l.max_future_bytes = future;
        l.max_index_bytes = 2 * 1024 * 1024;
        l.max_index_entries = KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES;
        l.max_bootstrap_bytes = 1024 * 1024;
        l.max_reader_bytes = 262144;
        l.max_export_pin_bytes = 16 * 1024 * 1024;
        l.max_writer_queue_bytes = 1024 * 1024;
        l.max_snapshot_bytes = 2 * 1024 * 1024;
        auto layout = kirino::dvr::budget_layout(l);
        std::cout << "P=" << past << " F=" << future << " R=" << layout.live_bytes
                  << " recommended=" << layout.recommended_bytes
                  << " framing=" << layout.framing_bytes << '\n';
      }
      return 0;
    }
    if (argc == 1 || std::string_view(argv[1]) == "ts")
      history_capacity_keeps_live_edge(false);
    if (argc == 1 || std::string_view(argv[1]) == "tlv")
      history_capacity_keeps_live_edge(true);
    if (argc == 1 || std::string_view(argv[1]) == "disabled")
      all_disabled_recommendation_is_a_valid_explicit_cap();
    if (argc == 1) {
      history_seals_during_recording(false);
      history_seals_during_recording(true);
      mmt_parser_failure_only_seals_history();
      for (bool cancel : {false, true})
        for (bool tlv : {false, true})
          retained_terminal_result_does_not_hold_transient(cancel, tlv);
      tlv_bootstrap_pin_limit_falls_back_only_at_live_edge();
      live_edge_does_not_copy_ts_index_receipts();
      recommended_covers_full_history_and_restart(false);
      recommended_covers_full_history_and_restart(true);
      disabled_history_feed_and_record_share_framing(false);
      disabled_history_feed_and_record_share_framing(true);
      recommended_and_validation_contract();
    }
    std::cout << "dvr_recording_budget: " << (argc == 1 ? 17 : 1) << " passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
