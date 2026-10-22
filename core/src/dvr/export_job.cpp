// SPDX-License-Identifier: MPL-2.0
#include "export_job.hpp"
#include "api/monotonic_id.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>

namespace {
std::atomic<uint64_t> next_job_id{1};
}

namespace kirino::dvr {
KirinoStatus export_create(KirinoDVR *d, const KirinoDVRRange *range, const char *path,
                           const KirinoTSWriteOptions *options, const FileOps &ops,
                           KirinoTSWriteJob **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d || !range || !path || !*path || ::strnlen(path, 4097) > 4096)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (!d->index)
    return KIRINO_UNSUPPORTED;
  const auto &begin = range->begin;
  const auto &end = range->end;
  if (begin.dvr_id != d->id || end.dvr_id != d->id || begin.source.value != end.source.value ||
      begin.source.value != kirino_source_identity_id(d->identity).value ||
      begin.timeline_epoch != end.timeline_epoch || begin.service.value != end.service.value ||
      begin.service.source.value != begin.source.value ||
      end.service.source.value != end.source.value || begin.index_revision > d->index->revision() ||
      end.index_revision > d->index->revision() || begin.pts90k >= end.pts90k)
    return KIRINO_INVALID_DATA;
  auto rap = d->index->access_point(begin, d->read_begin(), d->read_end());
  if (!rap)
    return KIRINO_UNSUPPORTED;
  int64_t first = INT64_MAX, last = INT64_MIN;
  for (const auto &p : d->index->points())
    if (p.position.service.value == begin.service.value &&
        p.position.timeline_epoch == begin.timeline_epoch && p.bootstrap_begin >= d->read_begin() &&
        p.end_offset <= d->read_end()) {
      if (p.random_access)
        first = std::min(first, p.position.pts90k);
      if (p.position.pts90k < INT64_MAX)
        last = std::max(last, p.position.pts90k + 1);
    }
  if (begin.pts90k < first || end.pts90k > last)
    return KIRINO_UNSUPPORTED;
  uint64_t end_offset = rap->end_offset;
  for (const auto &p : d->index->points())
    if (p.position.service.value == end.service.value &&
        p.position.timeline_epoch == end.timeline_epoch && p.position.pts90k < end.pts90k &&
        p.end_offset <= d->read_end())
      end_offset = std::max(end_offset, p.end_offset);
  if (d->index->boundary_end(begin.service, begin.timeline_epoch, end_offset) < end_offset)
    return KIRINO_UNSUPPORTED;
  if (d->jobs.size() >= d->limits.max_jobs)
    return KIRINO_LIMIT;
  return api::boundary([&] {
    auto pin_capacity = d->store->pin_capacity(rap->bootstrap_begin, end_offset);
    auto pin = d->export_pins->reserve(pin_capacity);
    auto chunk = size_t(std::min(uint64_t(65424), d->limits.max_writer_queue_bytes / 188 * 188));
    if (!chunk)
      return KIRINO_LIMIT;
    auto metadata = sizeof(KirinoTSWriteJob) + chunk + sizeof(TSWriter) +
                    (end_offset - rap->bootstrap_begin) / (188 * 64) * sizeof(PageSlice) +
                    2 * sizeof(PageSlice) + d->index->points().size() * sizeof(AccessPoint);
    auto allocation =
        d->budget->reserve(sizeof(KirinoTSWriteJob) + sizeof(TSWriter) + sizeof(WriteControl) + 64);
    auto buffer_allocation =
        d->budget->reserve(metadata - sizeof(KirinoTSWriteJob) - sizeof(TSWriter));
    auto result_allocation =
        d->budget->reserve(sizeof(KirinoTSWriteResult) + std::strlen(path) + 1);
    auto job = std::make_unique<KirinoTSWriteJob>();
    auto result = std::make_unique<KirinoTSWriteResult>();
    result->lease = std::move(result_allocation);
    result->destination = path;
    if (!api::allocate_monotonic(next_job_id, result->view.job_id))
      return KIRINO_LIMIT;
    result->view.requested_range = *range;
    result->view.actual_range = {rap->position, rap->position};
    result->view.begin_offset = rap->bootstrap_begin;
    result->view.destination = result->destination.c_str();
    job->lease = std::move(allocation);
    job->buffer_lease = std::move(buffer_allocation);
    job->pin_quota = std::move(pin);
    job->scratch.resize(chunk);
    job->receipts.reserve(d->index->points().size());
    for (const auto &p : d->index->points())
      if (p.position.service.value == begin.service.value &&
          p.position.timeline_epoch == begin.timeline_epoch && p.end_offset <= end_offset &&
          p.pes_offset >= rap->pes_offset)
        job->receipts.push_back(p);
    job->writer = std::make_unique<TSWriter>(ops);
    job->cursor = rap->bootstrap_begin;
    job->end_offset = end_offset;
    job->options = options ? *options : KirinoTSWriteOptions{};
    d->jobs.emplace(result->view.job_id, job->control);
    try {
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
  });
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
  auto &view = result->view;
  view.end = end;
  view.io_errno = error;
  writer->finish(view, options.synchronize_to_storage);
  view.end_offset = view.begin_offset + view.complete_packet_bytes;
  for (const auto &p : receipts)
    if (p.end_offset <= view.end_offset) {
      view.has_actual_range = true;
      if (view.actual_range.end.pts90k <= p.position.pts90k) {
        view.actual_range.end = p.position;
        ++view.actual_range.end.pts90k;
      }
    }
  view.partial_file =
      view.destination_created && view.end != KIRINO_TS_COMPLETED && view.end != KIRINO_TS_FINISHED;
  {
    std::lock_guard lock(owner->mutex);
    for (auto &page : pages)
      kirino::dvr::BytePageRing::unpin(page);
    pages.clear();
    pin_quota.reset();
    owner->jobs.erase(result->view.job_id);
  }
  std::vector<kirino::dvr::PageSlice>().swap(pages);
  std::vector<kirino::dvr::AccessPoint>().swap(receipts);
  std::vector<uint8_t>().swap(scratch);
  buffer_lease.reset();
  terminal = true;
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
  if (cursor == end_offset) {
    finish(KIRINO_TS_COMPLETED);
    return KIRINO_END;
  }
  return KIRINO_OK;
}

extern "C" {
KirinoStatus kirino_dvr_export_create(KirinoDVR *d, const KirinoDVRRange *range, const char *path,
                                      const KirinoTSWriteOptions *options, KirinoTSWriteJob **out) {
  return kirino::dvr::export_create(d, range, path, options, kirino::dvr::FileOps::system(), out);
}

KirinoStatus kirino_ts_write_job_step(KirinoTSWriteJob *job) {
  return job ? job->step() : KIRINO_INVALID_DATA;
}

void kirino_ts_write_job_cancel(KirinoTSWriteJob *job) {
  if (job)
    job->control->cancelled = true;
}

KirinoStatus kirino_ts_write_job_result(KirinoTSWriteJob *job, KirinoTSWriteResult **out) {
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
