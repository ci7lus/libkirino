// SPDX-License-Identifier: MPL-2.0
#include "recording_job.hpp"
#include "dvr/failure.hpp"
#include "input/input_internal.hpp"
#include "limits.hpp"
#include "tlv_index.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>

namespace kirino::dvr {
RecordingIngress::RecordingIngress(std::shared_ptr<Budget> budget, size_t capacity, size_t ranges,
                                   uint64_t cutoff, uint64_t begin, KirinoSourceID id)
    : lease(budget->reserve(sizeof(RecordingIngress))),
      storage_lease(budget->reserve(recording_storage_bytes(capacity, ranges))), bytes(capacity),
      max_ranges(ranges), wake_bytes(std::max<size_t>(capacity / 4, 1)), accepted_end(cutoff),
      initial_begin(begin), source(id) {
  continuity.fill(-1);
  intervals.reserve(max_ranges);
  if (begin < cutoff)
    intervals.push_back({id, transport_epoch, begin, cutoff, false, {}});
}

void RecordingIngress::finish(KirinoTSWriteEnd reason) {
  std::lock_guard lock(mutex);
  finish_locked(reason);
}

void RecordingIngress::finish_locked(KirinoTSWriteEnd reason) {
  if (!ended) {
    ended = true;
    end = reason;
    ready.notify_all();
  }
}

void WriteControl::cancel() {
  cancelled = true;
  if (recording)
    recording->finish(KIRINO_TS_CANCELLED);
}

void RecordingIngress::wait_for_input() {
  std::unique_lock lock(mutex);
  ready.wait(lock, [&] { return ended || occupied != 0; });
  // Coalesce small arrivals for at most one writer interval. A burst or a
  // terminal event wakes the writer immediately.
  ready.wait_for(lock, std::chrono::milliseconds(5),
                 [&] { return ended || occupied >= wake_bytes; });
}

void RecordingIngress::append(std::span<const uint8_t> packet, uint64_t offset) {
  std::lock_guard lock(mutex);
  if (ended)
    return;
  if (offset != accepted_end) {
    finish_locked(KIRINO_TS_INPUT_FAILED);
    return;
  }
  if (!tlv) {
    auto pid = uint16_t((packet[1] & 31) << 8 | packet[2]);
    bool adaptation = (packet[3] & 0x20) && packet[4] && packet[4] <= 183;
    bool discontinuity = adaptation && (packet[5] & 0x80);
    if (discontinuity || (packet[1] & 0x80))
      pending_gap = true;
    if (packet[3] & 0x10) {
      auto cc = int8_t(packet[3] & 15);
      auto previous = continuity[pid];
      if (previous >= 0 && cc != previous && cc != ((previous + 1) & 15))
        pending_gap = true;
      continuity[pid] = cc;
    }
  }
  bool new_range = intervals.empty() || pending_gap;
  if (packet.size() > bytes.size() - occupied || (new_range && intervals.size() == max_ranges)) {
    finish_locked(KIRINO_TS_QUEUE_LIMIT);
    return;
  }
  if (pending_gap) {
    if (transport_epoch == UINT64_MAX) {
      finish_locked(KIRINO_TS_QUEUE_LIMIT);
      return;
    }
    ++transport_epoch;
    pending_gap = false;
  }
  if (new_range)
    intervals.push_back({source, transport_epoch, offset, offset, false, {}});
  auto position = (head + occupied) % bytes.size();
  auto first = std::min(packet.size(), bytes.size() - position);
  std::memcpy(bytes.data() + position, packet.data(), first);
  std::memcpy(bytes.data(), packet.data() + first, packet.size() - first);
  const auto before = occupied;
  occupied += packet.size();
  accepted_end += packet.size();
  intervals.back().end_offset = accepted_end;
  if (before == 0 || (before < wake_bytes && occupied >= wake_bytes))
    ready.notify_all();
}

RecordingIngress::Batch RecordingIngress::peek() const {
  std::lock_guard lock(mutex);
  const auto size = std::min({occupied, bytes.size() - head, size_t(65424)});
  return {std::span<const uint8_t>(bytes).subspan(head, size), tlv,
          ended ? std::optional{end} : std::nullopt};
}

void RecordingIngress::acknowledge(size_t count) {
  std::lock_guard lock(mutex);
  if (count > occupied)
    throw api::Error{KIRINO_INVALID_DATA};
  head = (head + count) % bytes.size();
  occupied -= count;
}

void RecordingIngress::gap() {
  std::lock_guard lock(mutex);
  pending_gap = true;
}

void RecordingIngress::use_tlv() {
  std::lock_guard lock(mutex);
  tlv = true;
}

void RecordingIngress::release_storage() {
  std::lock_guard lock(mutex);
  std::vector<uint8_t>().swap(bytes);
  std::vector<KirinoTSSavedRange>().swap(intervals);
  occupied = 0;
  storage_lease.reset();
}

// Saves original TLV from the bootstrap of the access point it starts at, so the
// file plays on its own. Without history, the file starts at the next packet and
// plays from the first repeated context.
static KirinoStatus record_tlv_locked(KirinoDVR *d, const KirinoDVRRecordingStart *start,
                                      const char *path, const KirinoTSWriteOptions *options,
                                      const FileOps &ops, KirinoTSWriteJob **out,
                                      KirinoDVRFailureDetail *detail) {
  if (d->jobs.size() >= d->limits.max_jobs)
    return resource_limit(detail, KIRINO_DVR_RESOURCE_JOB_COUNT, KIRINO_DVR_UNIT_COUNT, 1,
                          d->jobs.size(), d->limits.max_jobs);
  const auto *index = d->tlv_index();
  uint64_t begin = d->received_end;
  const TLVIndex::Point *anchor = nullptr;
  KirinoDVRRange request{};
  if (start->kind == KIRINO_DVR_RECORD_POSITION) {
    if (!index)
      return KIRINO_UNSUPPORTED;
    const auto &pos = start->position;
    if (pos.dvr_id != d->id || pos.source.value != kirino_source_identity_id(d->identity).value ||
        pos.service.source.value != pos.source.value || pos.transport != KIRINO_DVR_TRANSPORT_TLV)
      return KIRINO_INVALID_DATA;
    anchor = index->access_point(pos, d->read_begin(), d->read_end());
    if (!anchor || d->read_end() != d->received_end ||
        index->boundary_end(pos.service, pos.timeline_epoch, d->received_end) < d->received_end)
      return KIRINO_UNSUPPORTED;
    request = {pos, pos};
  } else if (index && d->read_end() == d->received_end) {
    anchor = index->latest_access_point(d->read_begin(), d->read_end());
  }
  if (anchor)
    begin = *anchor->bootstrap;
  return kirino::dvr::boundary(
      [&] {
        const auto capacity = d->limits.max_writer_queue_bytes;
        if (!capacity || capacity > SIZE_MAX)
          return resource_limit(detail, KIRINO_DVR_RESOURCE_WRITER_QUEUE, KIRINO_DVR_UNIT_BYTES, 1,
                                0, capacity);
        auto ranges = budget_layout(d->limits).range_count;
        auto ingress =
            std::make_shared<RecordingIngress>(d->budget, size_t(capacity), ranges, d->received_end,
                                               begin, kirino_source_identity_id(d->identity));
        ingress->tlv = true;
        ingress->receive_mutex = d->receive_mutex;
        d->framed_recording();
        const bool positioned = start->kind == KIRINO_DVR_RECORD_POSITION;
        KirinoDVRFailureDetail local{};
        auto status = admit_write_locked(d, positioned ? &request : nullptr, path, options, ops,
                                         begin, d->received_end, nullptr, ingress, out, &local);
        if (status == KIRINO_LIMIT && local.has_resource && !positioned && anchor) {
          anchor = nullptr;
          begin = d->received_end;
          ingress->initial_begin = begin;
          ingress->intervals.clear();
          local = {};
          status = admit_write_locked(d, nullptr, path, options, ops, begin, begin, nullptr,
                                      ingress, out, &local);
        }
        if (status != KIRINO_OK) {
          if (detail) {
            detail->has_resource = local.has_resource;
            detail->resource = local.resource;
          }
          return status;
        }
        auto &view = (*out)->result->view;
        view.live_edge = !positioned;
        if (anchor) {
          view.bootstrap_reason = KIRINO_DVR_AVAILABLE;
          view.actual_range = {index->position(*anchor), index->position(*anchor)};
        }
        return KIRINO_OK;
      },
      detail);
}

KirinoStatus record_create(KirinoDVR *d, const KirinoDVRRecordingStart *start, const char *path,
                           const KirinoTSWriteOptions *options, const FileOps &ops,
                           KirinoTSWriteJob **out, KirinoDVRFailureDetail *detail) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d || !start || !path || !*path || ::strnlen(path, 4097) > 4096 ||
      (start->kind != KIRINO_DVR_RECORD_LIVE_EDGE && start->kind != KIRINO_DVR_RECORD_POSITION))
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->finished)
    return KIRINO_END;
  if (d->transport_identified && d->transport == KIRINO_DVR_TRANSPORT_TLV)
    return record_tlv_locked(d, start, path, options, ops, out, detail);
  if (d->jobs.size() >= d->limits.max_jobs)
    return resource_limit(detail, KIRINO_DVR_RESOURCE_JOB_COUNT, KIRINO_DVR_UNIT_COUNT, 1,
                          d->jobs.size(), d->limits.max_jobs);
  uint64_t begin = d->received_end;
  const AccessPoint *rap = nullptr;
  KirinoDVRRange request{};
  if (start->kind == KIRINO_DVR_RECORD_POSITION) {
    if (!d->ts_index())
      return KIRINO_UNSUPPORTED;
    const auto &pos = start->position;
    if (pos.dvr_id != d->id || pos.source.value != kirino_source_identity_id(d->identity).value ||
        pos.service.source.value != pos.source.value)
      return KIRINO_INVALID_DATA;
    rap = d->ts_index()->access_point(pos, d->read_begin(), d->read_end());
    if (!rap || d->read_end() != d->received_end)
      return KIRINO_UNSUPPORTED;
    begin = rap->bootstrap->begin;
    request = {pos, pos};
  }
  return kirino::dvr::boundary(
      [&] {
        auto capacity64 = d->limits.max_writer_queue_bytes / 188 * 188;
        if (!capacity64 || capacity64 > SIZE_MAX)
          return resource_limit(detail, KIRINO_DVR_RESOURCE_WRITER_QUEUE, KIRINO_DVR_UNIT_BYTES,
                                188, 0, d->limits.max_writer_queue_bytes);
        auto ranges = budget_layout(d->limits).range_count;
        auto ingress = std::make_shared<RecordingIngress>(d->budget, size_t(capacity64), ranges,
                                                          d->received_end, begin,
                                                          kirino_source_identity_id(d->identity));
        if (rap) {
          if (!d->ts_index()->history_intervals(start->position, begin, d->received_end,
                                                ingress->intervals, ranges))
            return KIRINO_LIMIT;
          if (!ingress->intervals.empty())
            ingress->transport_epoch = ingress->intervals.back().transport_epoch;
        }
        ingress->receive_mutex = d->receive_mutex;
        std::unique_ptr<transport::TSFramer> framer;
        std::vector<uint8_t> prefix;
        std::shared_ptr<Lease> normalizer;
        auto observation = d->normalization_observation;
        if (!d->framer) {
          if (!d->control) {
            normalizer = d->budget->reserve(budget_layout(d->limits).framing_bytes);
            prefix.reserve(KirinoDVR::classify_bytes);
          }
          framer = std::make_unique<transport::TSFramer>();
          auto status = next_acquisition(*d->identity, observation);
          if (status != KIRINO_OK)
            return status;
        }
        auto status = admit_write_locked(d, rap ? &request : nullptr, path, options, ops, begin,
                                         d->received_end, rap, ingress, out, detail);
        if (status == KIRINO_OK && framer) {
          if (normalizer) {
            d->control = std::move(normalizer);
            d->prefix = std::move(prefix);
          }
          d->framer = std::move(framer);
          d->normalization_observation = observation;
          (*out)->result->view.source_observation = observation;
        }
        return status;
      },
      detail);
}
} // namespace kirino::dvr

extern "C" {
KirinoStatus kirino_dvr_record_create(KirinoDVR *d, const KirinoDVRRecordingStart *s,
                                      const char *path, const KirinoTSWriteOptions *options,
                                      KirinoTSWriteJob **out, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_RECORD, [&]() -> KirinoStatus {
    return kirino::dvr::record_create(d, s, path, options, kirino::dvr::FileOps::system(), out,
                                      detail);
  });
}

KirinoStatus kirino_ts_write_job_finish(KirinoTSWriteJob *job, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_FINISH, [&]() -> KirinoStatus {
    if (!job)
      return KIRINO_INVALID_DATA;
    if (!job->control->recording)
      return KIRINO_INVALID_DATA;
    if (job->control->terminal)
      return KIRINO_END;
    std::lock_guard receive_lock(*job->control->recording->receive_mutex);
    job->control->recording->finish(KIRINO_TS_FINISHED);
    return KIRINO_OK;
  });
}
}
