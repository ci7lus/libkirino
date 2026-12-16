// SPDX-License-Identifier: MPL-2.0
#include "remote_cache.hpp"
#include "api/monotonic_id.hpp"
#include "dvr/failure.hpp"
#include "limits.hpp"
#include "reader.hpp"
#include <algorithm>
#include <cstring>

namespace {
std::atomic<uint64_t> next_id{1};
}

KirinoRemoteCache::KirinoRemoteCache(KirinoSourceIdentity *source, uint64_t past,
                                     const KirinoDVRLimits &l)
    : identity(source), limits(kirino::dvr::resolve_limits(l)),
      budget(std::make_shared<kirino::dvr::Budget>(l.max_total_bytes)),
      readers(std::make_shared<kirino::dvr::Budget>(l.max_reader_bytes,
                                                    KIRINO_DVR_RESOURCE_READER_BYTES)) {
  if (!l.max_total_bytes || past > SIZE_MAX || past > l.max_total_bytes || (past && past < 188))
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  allocation =
      budget->reserve(sizeof(KirinoRemoteCache) + sizeof(kirino::transport::TSFramer) + 4096);
  if (identity)
    kirino_source_identity_retain(identity);
  else if (kirino_source_identity_create(&identity) != KIRINO_OK)
    throw kirino::api::Error{KIRINO_LIMIT};
  try {
    limits.max_past_bytes = past / 188 * 188;
    limits.max_future_bytes = 0;
    if (past)
      reset(0);
  } catch (...) {
    kirino_source_identity_release(identity);
    throw;
  }
}

KirinoRemoteCache::~KirinoRemoteCache() { kirino_source_identity_release(identity); }

void KirinoRemoteCache::reset(uint64_t raw) {
  uint64_t fresh = 0;
  if (!kirino::api::allocate_monotonic(next_id, fresh))
    throw kirino::api::Error{KIRINO_LIMIT};
  auto next_ring =
      std::make_unique<kirino::dvr::BytePageRing>(size_t(limits.max_past_bytes), budget);
  next_ring->start_at(raw);
  auto next_index = std::make_unique<kirino::dvr::TransportIndex>(identity, fresh, limits, budget);
  auto next_framer = std::make_unique<kirino::transport::TSFramer>();
  ring = std::move(next_ring);
  index = std::move(next_index);
  framer = std::move(next_framer);
  normalized = 0;
  id = fresh;
  valid = true;
}

void KirinoRemoteCache::packet(std::span<const uint8_t> bytes, uint64_t raw, size_t stride) {
  auto begin = index->retained_normalized(ring->begin(), normalized);
  index->observe(bytes, normalized, raw, stride, begin);
  normalized += 188;
}

void KirinoRemoteCache::gap(uint64_t) { index->gap(normalized); }

namespace kirino::dvr {
RemoteReader::RemoteReader(KirinoRemoteCache *c, uint64_t first, uint64_t last)
    : owner(c), begin(first), end(last), cursor(first) {
  auto bytes = 4096 + sizeof(RemoteReader) + sizeof(KirinoDVRReader) +
               size_t((last - first) / (188 * 64) + 2) * sizeof(PageSlice);
  allocation = c->budget->reserve(bytes);
  reader_allocation = c->readers->reserve(bytes);
  slices = c->ring->pin(first, last);
  kirino_remote_cache_retain(c);
  ++c->reader_count;
}

RemoteReader::~RemoteReader() {
  {
    std::lock_guard lock(owner->mutex);
    for (auto &slice : slices)
      BytePageRing::unpin(slice);
    --owner->reader_count;
  }
  kirino_remote_cache_release(owner);
}

KirinoSourceInfo RemoteReader::info() const { return {true, true, true, end}; }

KirinoReadResult RemoteReader::read(uint8_t *data, size_t maximum) {
  std::lock_guard lock(owner->mutex);
  if (!data || !maximum)
    return {KIRINO_INVALID_DATA, 0, cursor};
  if (cancelled || owner->cancelled) {
    reason = KIRINO_DVR_CANCELLED;
    return {KIRINO_CANCELLED, 0, cursor};
  }
  if (interrupted) {
    interrupted = false;
    return {KIRINO_AGAIN, 0, cursor};
  }
  if (cursor == end)
    return {KIRINO_END, 0, cursor};
  auto start = cursor;
  auto count = size_t(std::min<uint64_t>({maximum, 65424, end - cursor}));
  auto first = std::partition_point(slices.begin(), slices.end(), [this](const PageSlice &slice) {
    return slice.logical_offset + slice.count <= cursor;
  });
  for (auto slice = first; slice != slices.end() && cursor - start < count; ++slice) {
    auto within = size_t(cursor - slice->logical_offset);
    auto n = std::min(count - size_t(cursor - start), slice->count - within);
    std::memcpy(data + (cursor - start), slice->page->data.get() + slice->offset + within, n);
    cursor += n;
  }
  return {KIRINO_OK, size_t(cursor - start), start};
}

KirinoSeekResult RemoteReader::seek(int64_t offset, KirinoSeekWhence whence) {
  std::lock_guard lock(owner->mutex);
  if (cancelled || owner->cancelled)
    return {KIRINO_CANCELLED, -1};
  __int128 base = whence == KIRINO_SEEK_SET   ? 0
                  : whence == KIRINO_SEEK_CUR ? cursor
                  : whence == KIRINO_SEEK_END ? end
                                              : -1;
  auto target = base + offset;
  if (base < 0 || target < begin || target > end || target > INT64_MAX)
    return {KIRINO_UNSUPPORTED, -1};
  cursor = uint64_t(target);
  return {KIRINO_OK, int64_t(cursor)};
}
} // namespace kirino::dvr

extern "C" {
KirinoStatus kirino_remote_cache_create(KirinoSourceIdentity *source, uint64_t past,
                                        const KirinoDVRLimits *limits, KirinoRemoteCache **out,
                                        KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_CACHE, [&]() -> KirinoStatus {
    if (!out)
      return KIRINO_INVALID_DATA;
    *out = nullptr;
    if (!limits)
      return KIRINO_INVALID_DATA;
    return kirino::dvr::boundary(
        [&] {
          *out = new KirinoRemoteCache(source, past, *limits);
          return KIRINO_OK;
        },
        detail);
  });
}

void kirino_remote_cache_retain(KirinoRemoteCache *c) {
  if (c)
    ++c->references;
}

void kirino_remote_cache_release(KirinoRemoteCache *c) {
  if (c && --c->references == 0)
    delete c;
}

KirinoStatus kirino_remote_cache_memory_usage(KirinoRemoteCache *c, KirinoDVRMemoryUsage *out) {
  if (!c || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(c->mutex);
  auto total = c->budget->used();
  auto storage = c->budget->storage();
  *out = {storage, total - storage, c->budget->peak()};
  return KIRINO_OK;
}

void kirino_remote_cache_cancel(KirinoRemoteCache *c) {
  if (c) {
    std::lock_guard lock(c->mutex);
    c->cancelled = true;
  }
}

bool kirino_remote_cache_retained_range(KirinoRemoteCache *c, uint64_t *begin, uint64_t *end) {
  if (!c || !begin || !end)
    return false;
  std::lock_guard lock(c->mutex);
  if (c->cancelled || !c->valid || !c->ring || c->ring->begin() == c->ring->end())
    return false;
  *begin = c->ring->begin();
  *end = c->ring->end();
  return true;
}

KirinoStatus kirino_remote_cache_feed(KirinoRemoteCache *c, const uint8_t *bytes, size_t count,
                                      uint64_t offset, KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_FEED, [&]() -> KirinoStatus {
    if (!c || (!bytes && count) || count > UINT64_MAX - offset)
      return KIRINO_INVALID_DATA;
    std::lock_guard lock(c->mutex);
    if (c->cancelled)
      return KIRINO_CANCELLED;
    if (!c->ring)
      return KIRINO_OK;
    if (!c->valid)
      return KIRINO_LIMIT;
    auto status = kirino::dvr::boundary(
        [&] {
          if (offset != c->ring->end())
            c->reset(offset);
          c->ring->append({bytes, count}, offset);
          c->framer->feed({bytes, count}, offset, false, *c);
          return KIRINO_OK;
        },
        detail);
    if (status != KIRINO_OK)
      c->valid = false;
    return status;
  });
}

KirinoReadResult kirino_remote_cache_copy(KirinoRemoteCache *c, uint64_t offset, uint8_t *bytes,
                                          size_t count) {
  if (!c || !bytes || !count)
    return {KIRINO_INVALID_DATA, 0, offset};
  std::lock_guard lock(c->mutex);
  if (c->cancelled)
    return {KIRINO_CANCELLED, 0, offset};
  if (!c->valid || !c->ring || offset < c->ring->begin() || offset >= c->ring->end())
    return {KIRINO_UNSUPPORTED, 0, offset};
  return {KIRINO_OK, c->ring->copy(offset, {bytes, std::min(count, size_t(65424))}), offset};
}

KirinoStatus kirino_remote_cache_reader_create(KirinoRemoteCache *c, KirinoTime time,
                                               KirinoDVRReaderResult *out,
                                               KirinoDVRFailureDetail *detail) {
  return kirino::dvr::call(detail, KIRINO_DVR_STAGE_CACHE, [&]() -> KirinoStatus {
    if (!c || !out || !time.valid || time.timescale <= 0)
      return KIRINO_INVALID_DATA;
    *out = {};
    out->reason = KIRINO_DVR_INSUFFICIENT_BOOTSTRAP;
    std::lock_guard lock(c->mutex);
    if (c->cancelled) {
      out->reason = KIRINO_DVR_CANCELLED;
      return KIRINO_OK;
    }
    if (!c->index) {
      out->reason = KIRINO_DVR_DISABLED;
      return KIRINO_OK;
    }
    if (!c->valid || c->reader_count >= c->limits.max_readers) {
      out->reason = KIRINO_DVR_LIMIT;
      return KIRINO_OK;
    }
    auto status = kirino::dvr::boundary(
        [&]() -> KirinoStatus {
          auto ticks = __int128(time.value) * 90000 / time.timescale;
          if (ticks < INT64_MIN || ticks > INT64_MAX)
            return KIRINO_INVALID_DATA;
          std::optional<KirinoDVRPosition> target;
          struct Search {
            __int128 ticks;
            std::optional<KirinoDVRPosition> target;
            bool ambiguous = false;
          } search{ticks, {}};
          c->index->visit_ranges(
              0, UINT64_MAX, &search, [](void *context, const KirinoDVRRange &range) {
                auto &s = *static_cast<Search *>(context);
                if (s.ticks >= range.begin.ts.pts90k && s.ticks < range.end.ts.pts90k) {
                  if (s.target) {
                    s.ambiguous = true;
                    return;
                  }
                  s.target = range.begin;
                  s.target->ts.pts90k = int64_t(s.ticks);
                  s.target->ts.pes_offset = UINT64_MAX;
                }
              });
          if (search.ambiguous)
            return KIRINO_OK;
          target = search.target;
          if (!target)
            return KIRINO_OK;
          auto rap = c->index->access_point(*target, 0, c->normalized);
          if (!rap)
            return KIRINO_OK;
          auto first = c->index->raw_packet(rap->bootstrap->begin),
               last = c->index->raw_packet(rap->end_offset - 188);
          auto pcr = c->index->raw_packet(rap->bootstrap->pcr_offset);
          if (!first || !last || !pcr)
            return KIRINO_OK;
          auto begin = first->first - (first->second == 192 ? 4 : 0);
          auto end = last->first - (last->second == 192 ? 4 : 0) + last->second;
          auto cutoff = c->ring->end();
          auto boundary =
              c->index->boundary_end(target->service, target->timeline_epoch, UINT64_MAX);
          if (boundary != UINT64_MAX) {
            auto raw = c->index->raw_packet(boundary);
            if (!raw)
              return KIRINO_OK;
            cutoff = raw->first - (raw->second == 192 ? 4 : 0);
          }
          if (begin < c->ring->begin() || end > cutoff || cutoff <= begin)
            return KIRINO_OK;
          auto *reader =
              new KirinoDVRReader(std::make_unique<kirino::dvr::RemoteReader>(c, begin, cutoff));
          out->reader = reader;
          out->requested = *target;
          out->access_point = c->index->position(*rap);
          out->clock = {KIRINO_DVR_RAW_HTTP,
                        c->id,
                        target->source,
                        target->service,
                        target->timeline_epoch,
                        begin,
                        end,
                        pcr->first,
                        rap->bootstrap->raw_pcr,
                        rap->bootstrap->expanded_pcr,
                        int64_t(ticks),
                        rap->ts_service_id,
                        KIRINO_DVR_TRANSPORT_TS,
                        {}};
          out->reason = KIRINO_DVR_AVAILABLE;
          return KIRINO_OK;
        },
        detail);
    if (status == KIRINO_LIMIT) {
      out->reason = KIRINO_DVR_LIMIT;
      return KIRINO_OK;
    }
    return status;
  });
}
}
