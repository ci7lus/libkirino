// SPDX-License-Identifier: MPL-2.0
#include "limits.hpp"
#include "recording_job.hpp"
#include "tlv_index.hpp"
#include "transport_index.hpp"
#include <algorithm>

namespace kirino::dvr {
KirinoDVRLimits resolve_limits(KirinoDVRLimits limits) {
  if (limits.max_index_entries == KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES) {
    constexpr auto charge =
        std::min(sizeof(AccessPoint), sizeof(TLVIndex::Point)) + index_point_overhead;
    limits.max_index_entries = std::max(uint64_t{1}, limits.max_index_bytes / charge);
  }
  return limits;
}

namespace {
size_t add(size_t a, size_t b) {
  if (b > SIZE_MAX - a)
    throw api::Error{KIRINO_INVALID_DATA};
  return a + b;
}

size_t mul(size_t a, size_t b) {
  if (a && b > SIZE_MAX / a)
    throw api::Error{KIRINO_INVALID_DATA};
  return a * b;
}

size_t native(uint64_t value) {
  if (value > SIZE_MAX)
    throw api::Error{KIRINO_INVALID_DATA};
  return size_t(value);
}

size_t history_capacity(KirinoDVRLimits limits) {
  const auto past = native(limits.max_past_bytes), future = native(limits.max_future_bytes);
  if ((past && past < 188) || (future && future < 188))
    throw api::Error{KIRINO_INVALID_DATA};
  (void)add(past, future);
  return past ? add(past / 188 * 188, future / 188 * 188) : 0;
}
} // namespace

size_t write_job_bytes() {
  return sizeof(KirinoTSWriteJob) + sizeof(TSWriter) + sizeof(WriteControl) + 64;
}

size_t write_buffer_bytes(size_t chunk, uint64_t span, size_t ts_receipts, size_t tlv_receipts) {
  const auto slices = span ? add(native(span / BytePageRing::page_size), 2) : 0;
  return add(add(chunk, mul(slices, sizeof(PageSlice))),
             add(mul(ts_receipts, sizeof(KirinoTSWriteJob::TSReceipt)),
                 mul(tlv_receipts, sizeof(KirinoTSWriteJob::TLVReceipt))));
}

size_t write_result_bytes(size_t path_bytes, size_t ranges) {
  return add(add(sizeof(KirinoTSWriteResult), path_bytes), mul(ranges, sizeof(KirinoTSSavedRange)));
}

size_t recording_storage_bytes(size_t queue, size_t ranges) {
  return add(queue, mul(ranges, sizeof(KirinoTSSavedRange)));
}

void validate_limits(KirinoDVRLimits input) {
  const auto capacity = history_capacity(input);
  if (!input.max_total_bytes || input.max_total_bytes > SIZE_MAX ||
      capacity > input.max_total_bytes)
    throw api::Error{KIRINO_INVALID_DATA};
}

DVRLayout budget_layout(KirinoDVRLimits input) {
  auto l = resolve_limits(input);
  for (auto value : {l.max_past_bytes, l.max_future_bytes, l.max_index_bytes, l.max_index_entries,
                     l.max_bootstrap_bytes, l.max_snapshot_bytes, l.max_reader_bytes, l.max_readers,
                     l.max_jobs, l.max_export_pin_bytes, l.max_writer_queue_bytes})
    (void)native(value);
  const auto capacity = history_capacity(l);
  if (capacity && (!l.max_index_bytes || !l.max_index_entries || !l.max_snapshot_bytes))
    throw api::Error{KIRINO_INVALID_DATA};
  constexpr size_t page = BytePageRing::page_size;
  const auto slots = capacity ? 1 + (capacity - 1) / page : 0;
  const auto framing = sizeof(KirinoDVR) + sizeof(transport::TSFramer) + sizeof(TLVFramer) +
                       TLVFramer::capacity + KirinoDVR::classify_bytes;
  const auto ranges = size_t(std::clamp(l.max_index_entries, uint64_t(1), uint64_t(4096)));
  const auto storage = recording_storage_bytes(native(l.max_writer_queue_bytes), ranges);
  const auto job = write_job_bytes(), result = write_result_bytes(4097, ranges);
  const bool recording = l.max_jobs && l.max_writer_queue_bytes >= 188;
  auto live = recording ? add(add(sizeof(RecordingIngress), storage), add(job, result)) : 0;
  if (recording && !capacity)
    live = add(live, framing);
  size_t history = 0;
  if (capacity) {
    history = add(add(capacity, mul(slots, sizeof(Page) + sizeof(std::shared_ptr<Page>))),
                  native(l.max_index_bytes));
    history = add(history, add(framing, TLVIndex::parse_bytes));
    history =
        add(history, add(native(l.max_index_bytes), mul(slots, sizeof(std::shared_ptr<Page>))));
  }
  auto recommended = add(history, live);
  recommended = add(recommended, add(native(l.max_snapshot_bytes), native(l.max_reader_bytes)));
  const auto pin = native(l.max_export_pin_bytes);
  recommended = add(recommended, add(pin, mul(pin ? 1 + (pin - 1) / page : 0, sizeof(Page))));
  if (recording)
    recommended = add(recommended, add(sizeof(RecordingIngress), add(job, result)));
  return {l,       capacity, slots,  framing, ranges,
          storage, job,      result, live,    std::max(size_t(1), recommended)};
}
} // namespace kirino::dvr
