// SPDX-License-Identifier: MPL-2.0
#include "export_job.hpp"
#include "api/monotonic_id.hpp"
#include "dvr/failure.hpp"
#include "limits.hpp"
#include "recording_job.hpp"
#include "tlv_index.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>

namespace {
std::atomic<uint64_t> next_job_id{1};
}

namespace kirino::dvr {
static KirinoStatus export_tlv_locked(KirinoDVR *d, const KirinoDVRRange *range, const char *path,
                                      const KirinoTSWriteOptions *options, const FileOps &ops,
                                      KirinoTSWriteJob **out, KirinoDVRFailureDetail *detail) {
  const auto *index = d->tlv_index();
  const auto &begin = range->begin;
  const auto &end = range->end;
  if (begin.dvr_id != d->id || end.dvr_id != d->id || begin.source.value != end.source.value ||
      begin.source.value != kirino_source_identity_id(d->identity).value ||
      begin.timeline_epoch != end.timeline_epoch || begin.service.value != end.service.value ||
      begin.service.source.value != begin.source.value ||
      end.service.source.value != end.source.value || begin.index_revision > index->revision() ||
      end.index_revision > index->revision() || begin.transport != KIRINO_DVR_TRANSPORT_TLV ||
      end.transport != KIRINO_DVR_TRANSPORT_TLV || begin.timescale <= 0 || end.timescale <= 0 ||
      compare_time(position_time(begin), position_time(end)) >= 0)
    return KIRINO_INVALID_DATA;
  const auto *anchor = index->access_point(begin, d->read_begin(), d->read_end());
  if (!anchor)
    return KIRINO_UNSUPPORTED;
  uint64_t end_offset = anchor->end;
  const TLVIndex::Point *first = nullptr, *last = nullptr;
  index->each([&](const TLVIndex::Point &p) {
    if (p.service == end.service.value && p.epoch == end.timeline_epoch &&
        p.retained(d->read_begin(), d->read_end())) {
      if (p.playback_accessible() && p.has_bootstrap(d->read_begin(), d->read_end()) &&
          (!first || compare_time(p.time(), first->time()) < 0))
        first = &p;
      if (!last || compare_time(p.time(), last->time()) >= 0)
        last = &p;
      if (compare_time(p.time(), position_time(end)) < 0)
        end_offset = std::max(end_offset, p.end);
    }
  });
  if (!first || !last || compare_time(position_time(begin), first->time()) < 0)
    return KIRINO_UNSUPPORTED;
  auto available_end = last->time();
  if (available_end.value < INT64_MAX)
    ++available_end.value;
  if (compare_time(position_time(end), available_end) > 0)
    return KIRINO_UNSUPPORTED;
  if (index->boundary_end(begin.service, begin.timeline_epoch, end_offset) < end_offset)
    return KIRINO_UNSUPPORTED;
  if (d->jobs.size() >= d->limits.max_jobs)
    return resource_limit(detail, KIRINO_DVR_RESOURCE_JOB_COUNT, KIRINO_DVR_UNIT_COUNT, 1,
                          d->jobs.size(), d->limits.max_jobs);
  const auto status = admit_write_locked(d, range, path, options, ops, *anchor->bootstrap,
                                         end_offset, nullptr, {}, out, detail);
  if (status != KIRINO_OK)
    return status;
  auto &view = (*out)->result->view;
  view.bootstrap_reason = KIRINO_DVR_AVAILABLE;
  view.actual_range = {index->position(*anchor), index->position(*anchor)};
  return KIRINO_OK;
}

KirinoStatus export_create(KirinoDVR *d, const KirinoDVRRange *range, const char *path,
                           const KirinoTSWriteOptions *options, const FileOps &ops,
                           KirinoTSWriteJob **out, KirinoDVRFailureDetail *detail) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d || !range || !path || !*path || ::strnlen(path, 4097) > 4096)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->tlv_index())
    return export_tlv_locked(d, range, path, options, ops, out, detail);
  auto *index = d->ts_index();
  if (!index)
    return KIRINO_UNSUPPORTED;
  const auto &begin = range->begin;
  const auto &end = range->end;
  if (begin.dvr_id != d->id || end.dvr_id != d->id || begin.source.value != end.source.value ||
      begin.source.value != kirino_source_identity_id(d->identity).value ||
      begin.timeline_epoch != end.timeline_epoch || begin.service.value != end.service.value ||
      begin.service.source.value != begin.source.value ||
      end.service.source.value != end.source.value || begin.index_revision > index->revision() ||
      end.index_revision > index->revision() || begin.transport != KIRINO_DVR_TRANSPORT_TS ||
      end.transport != KIRINO_DVR_TRANSPORT_TS || begin.ts.pts90k >= end.ts.pts90k)
    return KIRINO_INVALID_DATA;
  auto rap = index->access_point(begin, d->read_begin(), d->read_end());
  if (!rap)
    return KIRINO_UNSUPPORTED;
  int64_t first = INT64_MAX, last = INT64_MIN;
  for (const auto &p : index->points())
    if (p.service == begin.service.value && p.epoch == begin.timeline_epoch &&
        p.has_bootstrap(d->read_begin(), d->read_end())) {
      if (p.playback_accessible())
        first = std::min(first, p.pts);
      if (p.pts < INT64_MAX)
        last = std::max(last, p.pts + 1);
    }
  if (begin.ts.pts90k < first || end.ts.pts90k > last)
    return KIRINO_UNSUPPORTED;
  uint64_t end_offset = rap->end_offset;
  for (const auto &p : index->points())
    if (p.service == end.service.value && p.epoch == end.timeline_epoch && p.pts < end.ts.pts90k &&
        p.has_bootstrap(d->read_begin(), d->read_end()))
      end_offset = std::max(end_offset, p.end_offset);
  if (index->boundary_end(begin.service, begin.timeline_epoch, end_offset) < end_offset)
    return KIRINO_UNSUPPORTED;
  if (d->jobs.size() >= d->limits.max_jobs)
    return resource_limit(detail, KIRINO_DVR_RESOURCE_JOB_COUNT, KIRINO_DVR_UNIT_COUNT, 1,
                          d->jobs.size(), d->limits.max_jobs);
  return admit_write_locked(d, range, path, options, ops, rap->bootstrap->begin, end_offset, rap,
                            {}, out, detail);
}

KirinoStatus admit_write_locked(KirinoDVR *d, const KirinoDVRRange *range, const char *path,
                                const KirinoTSWriteOptions *options, const FileOps &ops,
                                uint64_t begin_offset, uint64_t end_offset, const AccessPoint *rap,
                                std::shared_ptr<RecordingIngress> ingress, KirinoTSWriteJob **out,
                                KirinoDVRFailureDetail *detail) {
  return kirino::dvr::boundary(
      [&] {
        auto pin_capacity =
            begin_offset < end_offset ? d->store->pin_capacity(begin_offset, end_offset) : 0;
        auto pin = d->export_pins->reserve(pin_capacity);
        auto chunk =
            begin_offset < end_offset
                ? size_t(std::min(uint64_t(65424), d->limits.max_writer_queue_bytes / 188 * 188))
                : 0;
        if (begin_offset < end_offset && !chunk)
          return KIRINO_LIMIT;
        size_t ts_count = 0, tlv_count = 0;
        auto ts_matches = [&](const AccessPoint &p) {
          return begin_offset < end_offset && (!range || p.service == range->begin.service.value) &&
                 p.end_offset <= end_offset && p.pes_offset >= begin_offset;
        };
        auto tlv_matches = [&](const TLVIndex::Point &p) {
          return begin_offset < end_offset && (!range || p.service == range->begin.service.value) &&
                 p.end <= end_offset && p.begin >= begin_offset;
        };
        if (d->ts_index())
          for (const auto &p : d->ts_index()->points())
            if (ts_matches(p))
              ++ts_count;
        if (d->tlv_index())
          d->tlv_index()->each([&](const auto &p) {
            if (tlv_matches(p))
              ++tlv_count;
          });
        auto metadata = write_buffer_bytes(chunk, end_offset - begin_offset, ts_count, tlv_count);
        auto allocation = d->budget->reserve(write_job_bytes());
        auto buffer_allocation = d->budget->reserve(metadata);
        auto saved_capacity = ingress ? ingress->max_ranges : 1;
        auto result_allocation =
            d->budget->reserve(write_result_bytes(std::strlen(path) + 1, saved_capacity));
        auto job = std::make_unique<KirinoTSWriteJob>();
        auto result = std::make_unique<KirinoTSWriteResult>();
        result->lease = std::move(result_allocation);
        result->destination = path;
        result->saved_ranges.reserve(saved_capacity);
        if (!api::allocate_monotonic(next_job_id, result->view.job_id))
          return KIRINO_LIMIT;
        result->view.source_observation = d->normalization_observation;
        if (range)
          result->view.requested_range = *range;
        if (rap)
          result->view.actual_range = {d->ts_index()->position(*rap),
                                       d->ts_index()->position(*rap)};
        result->view.bootstrap_reason =
            rap ? KIRINO_DVR_AVAILABLE : KIRINO_DVR_INSUFFICIENT_BOOTSTRAP;
        result->view.recording = bool(ingress);
        result->view.live_edge = ingress && !rap;
        result->view.begin_offset = begin_offset;
        result->view.destination = result->destination.c_str();
        job->lease = std::move(allocation);
        job->buffer_lease = std::move(buffer_allocation);
        job->pin_quota = std::move(pin);
        job->scratch.resize(chunk);
        job->receipts.reserve(ts_count);
        if (d->ts_index())
          for (const auto &p : d->ts_index()->points())
            if (ts_matches(p))
              job->receipts.push_back({d->ts_index()->position(p), p.end_offset});
        job->tlv_receipts.reserve(tlv_count);
        if (const auto *tlv = d->tlv_index())
          tlv->each([&](const TLVIndex::Point &p) {
            if (tlv_matches(p))
              job->tlv_receipts.push_back(
                  {tlv->position(p), p.begin, p.end,
                   p.playback_accessible() && p.bootstrap && *p.bootstrap >= begin_offset});
          });
        job->writer = std::make_unique<TSWriter>(ops);
        job->writer->tlv = d->tlv_index() != nullptr ||
                           (d->transport_identified && d->transport == KIRINO_DVR_TRANSPORT_TLV);
        job->cursor = begin_offset;
        job->end_offset = end_offset;
        job->options = options ? *options : KirinoTSWriteOptions{};
        job->control->recording = std::move(ingress);
        d->jobs.emplace(result->view.job_id, job->control);
        try {
          if (begin_offset < end_offset)
            job->pages = d->store->pin(job->cursor, end_offset);
        } catch (...) {
          d->jobs.erase(result->view.job_id);
          throw;
        }
        job->result = result.release();
        job->owner = d;
        kirino_dvr_retain(d);
        *out = job.release();
        return KIRINO_OK;
      },
      detail);
}
} // namespace kirino::dvr

KirinoTSWriteJob::~KirinoTSWriteJob() {
  if (owner) {
    if (!terminal) {
      control->cancelled = true;
      finish(KIRINO_TS_CANCELLED);
    }
  }
  kirino_ts_write_result_release(result);
}

void KirinoTSWriteJob::finish(KirinoTSWriteEnd end, int error) {
  if (terminal)
    return;
  auto ingress = control->recording;
  if (ingress) {
    std::lock_guard lock(ingress->mutex);
    if ((end == KIRINO_TS_CANCELLED || end == KIRINO_TS_FINISHED) && ingress->ended &&
        (ingress->end == KIRINO_TS_QUEUE_LIMIT || ingress->end == KIRINO_TS_INPUT_FAILED))
      end = ingress->end;
    ingress->finish_locked(end);
  }
  auto &view = result->view;
  view.end = end;
  view.io_errno = error;
  view.transport = writer->tlv ? KIRINO_DVR_TRANSPORT_TLV : KIRINO_DVR_TRANSPORT_TS;
  writer->finish(view, options.synchronize_to_storage);
  view.end_offset = view.begin_offset + view.complete_packet_bytes;
  bool mixed_time = false;
  for (const auto &p : receipts)
    if (p.end_offset <= view.end_offset) {
      if (p.position.timeline_epoch != view.actual_range.begin.timeline_epoch)
        mixed_time = true;
      view.has_actual_range = true;
      if (view.actual_range.end.ts.pts90k <= p.position.ts.pts90k &&
          p.position.ts.pts90k < INT64_MAX) {
        view.actual_range.end = p.position;
        ++view.actual_range.end.ts.pts90k;
      }
    }
  if (mixed_time)
    view.has_actual_range = false;
  if (writer->tlv) {
    using kirino::dvr::compare_time;
    using kirino::dvr::position_time;
    const TLVReceipt *last = nullptr;
    const bool anchored = view.bootstrap_reason == KIRINO_DVR_AVAILABLE;
    auto first = view.actual_range.begin;
    bool have_first =
        anchored && std::any_of(tlv_receipts.begin(), tlv_receipts.end(), [&](const auto &p) {
          return p.position.service.value == first.service.value &&
                 p.position.timeline_epoch == first.timeline_epoch &&
                 p.position.tlv.tlv_offset == first.tlv.tlv_offset && p.end <= view.end_offset;
        });
    uint64_t first_offset = UINT64_MAX;
    for (const auto &p : tlv_receipts) {
      if (p.begin < view.begin_offset || p.end > view.end_offset)
        continue;
      if (!anchored && p.playback_accessible && p.begin < first_offset) {
        first = p.position;
        first_offset = p.begin;
        have_first = true;
      }
    }
    for (const auto &p : tlv_receipts)
      if (have_first && p.begin >= view.begin_offset && p.end <= view.end_offset &&
          p.position.timeline_epoch == first.timeline_epoch &&
          p.position.service.value == first.service.value &&
          compare_time(position_time(p.position), position_time(first)) >= 0 &&
          (!last || compare_time(position_time(p.position), position_time(last->position)) >= 0))
        last = &p;
    if (last && last->position.tlv.pts < INT64_MAX) {
      view.actual_range = {first, last->position};
      ++view.actual_range.end.tlv.pts;
      view.has_actual_range = true;
    }
  }
  view.partial_file =
      view.destination_created && view.end != KIRINO_TS_COMPLETED && view.end != KIRINO_TS_FINISHED;
  {
    std::lock_guard lock(owner->mutex);
    if (ingress) {
      std::lock_guard ingress_lock(ingress->mutex);
      auto accepted = ingress->accepted_end - ingress->initial_begin;
      view.unsaved_accepted_bytes =
          accepted > view.complete_packet_bytes ? accepted - view.complete_packet_bytes : 0;
      for (auto interval : ingress->intervals) {
        interval.end_offset = std::min(interval.end_offset, view.end_offset);
        if (interval.begin_offset >= interval.end_offset)
          continue;
        for (const auto &p : receipts)
          if (p.position.ts.pes_offset >= interval.begin_offset &&
              p.end_offset <= interval.end_offset) {
            if (!interval.has_observed_time)
              interval.observed_time = {p.position, p.position};
            interval.has_observed_time = true;
            if (p.position.ts.pts90k < interval.observed_time.begin.ts.pts90k)
              interval.observed_time.begin = p.position;
            if (p.position.ts.pts90k >= interval.observed_time.end.ts.pts90k &&
                p.position.ts.pts90k < INT64_MAX) {
              interval.observed_time.end = p.position;
              ++interval.observed_time.end.ts.pts90k;
            }
          }
        result->saved_ranges.push_back(interval);
      }
    } else if (view.complete_packet_bytes) {
      result->saved_ranges.push_back({view.requested_range.begin.source,
                                      view.requested_range.begin.timeline_epoch, view.begin_offset,
                                      view.end_offset, view.has_actual_range, view.actual_range});
    }
    if (ingress && (result->saved_ranges.size() > 1 || view.end_offset > end_offset))
      view.has_actual_range = false;
    view.saved_ranges = result->saved_ranges.data();
    view.saved_range_count = result->saved_ranges.size();
    for (auto &page : pages)
      kirino::dvr::BytePageRing::unpin(page);
    pages.clear();
    pin_quota.reset();
    owner->jobs.erase(result->view.job_id);
    if (!owner->store && owner->jobs.empty()) {
      owner->framer.reset();
      owner->tlv_framer.reset();
      std::vector<uint8_t>().swap(owner->prefix);
      owner->control.reset();
    }
  }
  std::vector<kirino::dvr::PageSlice>().swap(pages);
  std::vector<TSReceipt>().swap(receipts);
  std::vector<TLVReceipt>().swap(tlv_receipts);
  std::vector<uint8_t>().swap(scratch);
  if (ingress)
    ingress->release_storage();
  buffer_lease.reset();
  terminal = true;
  control->terminal = true;
  auto previous_owner = owner;
  owner = nullptr;
  kirino_dvr_release(previous_owner);
}

KirinoStatus KirinoTSWriteJob::step() {
  std::lock_guard lock(io);
  if (terminal)
    return KIRINO_END;
  if (control->cancelled) {
    finish(KIRINO_TS_CANCELLED);
    return KIRINO_END;
  }
  if (!opened) {
    auto error = writer->open(result->destination.c_str());
    if (error) {
      finish(KIRINO_TS_OPEN_FAILED, error);
      return KIRINO_END;
    }
    opened = true;
  }
  if (control->recording && cursor == end_offset) {
    auto ingress = control->recording;
    const auto batch = ingress->peek();
    writer->tlv = batch.tlv;
    if (batch.bytes.empty()) {
      if (batch.end) {
        finish(*batch.end);
        return KIRINO_END;
      }
      return KIRINO_AGAIN;
    }
    auto error = writer->write(batch.bytes, control->cancelled);
    if (error) {
      finish(error == ECANCELED ? KIRINO_TS_CANCELLED : KIRINO_TS_WRITE_FAILED, error);
      return KIRINO_END;
    }
    ingress->acknowledge(batch.bytes.size());
    if (control->cancelled) {
      finish(KIRINO_TS_CANCELLED);
      return KIRINO_END;
    }
    return KIRINO_OK;
  }
  auto n = size_t(std::min(uint64_t(scratch.size()), end_offset - cursor));
  size_t copied = 0;
  for (const auto &slice : pages) {
    if (!slice.page || cursor + copied >= slice.logical_offset + slice.count ||
        cursor + copied < slice.logical_offset)
      continue;
    auto within = size_t(cursor + copied - slice.logical_offset);
    auto count = std::min(n - copied, slice.count - within);
    std::memcpy(scratch.data() + copied, slice.page->data.get() + slice.offset + within, count);
    copied += count;
    if (copied == n)
      break;
  }
  if (copied != n) {
    finish(KIRINO_TS_WRITE_FAILED, EIO);
    return KIRINO_END;
  }
  auto error = writer->write({scratch.data(), n}, control->cancelled);
  if (error) {
    finish(error == ECANCELED ? KIRINO_TS_CANCELLED : KIRINO_TS_WRITE_FAILED, error);
    return KIRINO_END;
  }
  cursor += n;
  {
    std::lock_guard archive_lock(owner->mutex);
    for (auto &page : pages)
      if (page.page && page.logical_offset + page.count <= cursor)
        kirino::dvr::BytePageRing::unpin(page);
  }
  if (control->cancelled) {
    finish(KIRINO_TS_CANCELLED);
    return KIRINO_END;
  }
  if (cursor == end_offset && !control->recording) {
    finish(KIRINO_TS_COMPLETED);
    return KIRINO_END;
  }
  return KIRINO_OK;
}

extern "C" {
KirinoStatus kirino_dvr_export_create(KirinoDVR *d, const KirinoDVRRange *range, const char *path,
                                      const KirinoTSWriteOptions *options, KirinoTSWriteJob **out,
                                      KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_EXPORT, [&]() -> KirinoStatus {
    return kirino::dvr::export_create(d, range, path, options, kirino::dvr::FileOps::system(), out,
                                      detail);
  });
}

KirinoStatus kirino_ts_write_job_step(KirinoTSWriteJob *job, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_WRITE, [&]() -> KirinoStatus {
    return job ? job->step() : KIRINO_INVALID_DATA;
  });
}

KirinoStatus kirino_ts_write_job_run(KirinoTSWriteJob *job, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_WRITE, [&]() -> KirinoStatus {
    if (!job)
      return KIRINO_INVALID_DATA;
    for (;;) {
      auto status = job->step();
      if (status == KIRINO_AGAIN)
        job->control->recording->wait_for_input();
      else if (status != KIRINO_OK)
        return status;
    }
  });
}

void kirino_ts_write_job_cancel(KirinoTSWriteJob *job) {
  if (job)
    job->control->cancel();
}

KirinoStatus kirino_ts_write_job_result(KirinoTSWriteJob *job, KirinoTSWriteResult **out,
                                        KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_WRITE, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = nullptr;
    if (!job)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(job->io);
    if (!job->terminal)
      return KIRINO_AGAIN;
    kirino_ts_write_result_retain(job->result);
    *out = job->result;
    return KIRINO_OK;
  });
}

void kirino_ts_write_job_retain(KirinoTSWriteJob *job) {
  if (job)
    ++job->references;
}

void kirino_ts_write_job_release(KirinoTSWriteJob *job) {
  if (job && --job->references == 0)
    delete job;
}

const KirinoTSWriteResultView *kirino_ts_write_result_view(const KirinoTSWriteResult *r) {
  return r ? &r->view : nullptr;
}

void kirino_ts_write_result_retain(KirinoTSWriteResult *r) {
  if (r)
    ++r->references;
}

void kirino_ts_write_result_release(KirinoTSWriteResult *r) {
  if (r && --r->references == 0)
    delete r;
}
}
