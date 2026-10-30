// SPDX-License-Identifier: MPL-2.0
#include "io/source_internal.hpp"
#include "si/si_internal.hpp"
#include "si/ts_observer.hpp"
extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
}
#include <cstdio>

namespace kirino {
SourceIO::SourceIO(const KirinoSource &source)
    : original(source), reader(std::make_unique<InputReader>(source)) {}

SourceIO::~SourceIO() = default;

void SourceIO::attach(const KirinoSource &source, KirinoAnalysis *analysis, uint64_t first_offset,
                      bool shared_budget, std::optional<KirinoServiceSelector> playback_selection) {
  if (first_offset > uint64_t(INT64_MAX))
    throw kirino::api::Error{KIRINO_LIMIT};
  auto next_reader = std::make_unique<InputReader>(source);
  auto next_observer =
      std::make_unique<TSObserver>(analysis, true, shared_budget, playback_selection);
  reader = std::move(next_reader);
  observer = std::move(next_observer);
  origin = cursor = first_offset;
  logical_cursor = 0;
  linear = true;
  mapping_head = mapping_count = 0;
}

kirino::analysis::TSState *SourceIO::programs() const noexcept {
  return observer ? observer->programs() : nullptr;
}

void SourceIO::begin(uint64_t bytes, uint32_t milliseconds) {
  if (!byte_budget)
    reader->begin(bytes, UINT64_MAX, milliseconds);
}

void SourceIO::end() {
  if (!byte_budget)
    reader->end();
}

void SourceIO::begin_byte_seek(uint64_t bytes, uint32_t milliseconds) {
  byte_budget = true;
  reader->begin(bytes, 4096, milliseconds);
}

void SourceIO::end_byte_seek() {
  byte_budget = false;
  reader->end();
}

void SourceIO::cancel() noexcept { reader->cancel(); }

void SourceIO::seek_completed() noexcept {
  reader->seek_completed();
  if (observer)
    (void)observer->seek(cursor);
}

void SourceIO::suspend_deadline(bool suspended) { reader->suspend_deadline(suspended); }

bool SourceIO::interrupted() const noexcept { return reader->interrupted(); }

KirinoStatus SourceIO::status() const noexcept { return reader->status(); }

KirinoSourceInfo SourceIO::info() const noexcept { return reader->info(); }

void SourceIO::set_status(KirinoStatus status) noexcept { reader->set_status(status); }

int SourceIO::read(uint8_t *buffer, int capacity) noexcept {
  if (capacity <= 0)
    return AVERROR(EINVAL);
  auto result = reader->read(buffer, size_t(capacity));
  switch (result.status) {
  case KIRINO_OK:
    if (logical_cursor > uint64_t(INT64_MAX) - result.count) {
      reader->set_status(KIRINO_LIMIT);
      return AVERROR_EXIT;
    }
    remember(logical_cursor, result.physical_offset, result.count);
    logical_cursor += result.count;
    cursor = result.physical_offset + result.count;
    if (observer)
      (void)observer->observe({buffer, result.count}, result.physical_offset);
    return int(result.count);
  case KIRINO_END:
    return AVERROR_EOF;
  case KIRINO_CANCELLED:
  case KIRINO_LIMIT:
    return AVERROR_EXIT;
  case KIRINO_NO_MEMORY:
    return AVERROR(ENOMEM);
  case KIRINO_INVALID_DATA:
    return AVERROR_INVALIDDATA;
  default:
    return AVERROR(EIO);
  }
}

void SourceIO::remember(uint64_t logical, uint64_t physical, size_t count) noexcept {
  if (logical > UINT64_MAX - origin || origin + logical != physical)
    linear = false;
  if (mapping_count) {
    auto &last = mappings[(mapping_head + mapping_count - 1) % mappings.size()];
    if (last.logical + last.size == logical && last.physical + last.size == physical) {
      last.size += count;
      return;
    }
  }
  if (mapping_count == mappings.size()) {
    mapping_head = (mapping_head + 1) % mappings.size();
    --mapping_count;
  }
  mappings[(mapping_head + mapping_count) % mappings.size()] = {logical, physical, count};
  ++mapping_count;
}

int64_t SourceIO::physical_position(int64_t logical) const noexcept {
  if (logical < 0)
    return -1;
  auto position = uint64_t(logical);
  for (size_t n = mapping_count; n > 0; --n) {
    const auto &m = mappings[(mapping_head + n - 1) % mappings.size()];
    if (position >= m.logical && position - m.logical <= m.size) {
      auto physical = m.physical + (position - m.logical);
      return physical <= uint64_t(INT64_MAX) ? int64_t(physical) : -1;
    }
  }
  return -1;
}

bool SourceIO::whole_resource_read() const noexcept {
  auto capabilities = info();
  if (!capabilities.finite || !capabilities.length_known || origin || !linear ||
      reader->status() != KIRINO_END)
    return false;
  for (size_t n = 0; n < mapping_count; ++n) {
    const auto &m = mappings[(mapping_head + n) % mappings.size()];
    if (!m.logical && !m.physical && m.size == capabilities.length)
      return true;
  }
  return false;
}

int64_t SourceIO::seek(int64_t offset, int whence) noexcept {
  if (interrupted())
    return AVERROR_EXIT;
  auto capabilities = info();
  auto size = linear && capabilities.length_known && capabilities.length >= origin &&
                      capabilities.length - origin <= uint64_t(INT64_MAX)
                  ? int64_t(capabilities.length - origin)
                  : -1;
  if (whence == AVSEEK_SIZE)
    return size >= 0 ? size : AVERROR(ENOSYS);
  whence &= ~AVSEEK_FORCE;
  int64_t base;
  if (whence == SEEK_SET)
    base = 0;
  else if (whence == SEEK_CUR)
    base = int64_t(logical_cursor);
  else if (whence == SEEK_END && size >= 0)
    base = size;
  else
    return AVERROR(ENOSYS);
  if (offset < -base || (offset > 0 && offset > INT64_MAX - base))
    return AVERROR(EINVAL);
  auto logical = base + offset;
  auto physical = physical_position(logical);
  if (physical < 0 && linear && uint64_t(logical) <= uint64_t(INT64_MAX) - origin)
    physical = int64_t(origin + uint64_t(logical));
  if (physical < 0)
    return AVERROR(ENOSYS);
  ++seeks;
  auto result = reader->seek(physical, KIRINO_SEEK_SET);
  seek_status = result.status;
  if (result.status == KIRINO_UNSUPPORTED)
    return AVERROR(ENOSYS);
  if (result.status != KIRINO_OK || result.actual_offset < int64_t(origin) ||
      (!linear && result.actual_offset != physical))
    return AVERROR(EIO);
  if (result.actual_offset != physical) {
    seek_status = KIRINO_IO_ERROR;
    return AVERROR(EIO);
  }
  cursor = uint64_t(result.actual_offset);
  logical_cursor = linear ? cursor - origin : uint64_t(logical);
  remember(logical_cursor, cursor, 0);
  if (observer)
    (void)observer->seek(cursor);
  return int64_t(logical_cursor);
}
} // namespace kirino
