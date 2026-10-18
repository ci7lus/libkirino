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

void SourceIO::attach(const KirinoSource &source, KirinoAnalysis *analysis) {
  auto next_reader = std::make_unique<InputReader>(source);
  auto next_observer = std::make_unique<TSObserver>(analysis, true);
  reader = std::move(next_reader);
  observer = std::move(next_observer);
}

KirinoAnalysis *SourceIO::programs() const noexcept {
  return observer ? observer->programs() : nullptr;
}

void SourceIO::begin(uint64_t bytes, uint32_t milliseconds) {
  reader->begin(bytes, UINT64_MAX, milliseconds);
}

void SourceIO::end() { reader->end(); }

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

int64_t SourceIO::seek(int64_t offset, int whence) noexcept {
  if (interrupted())
    return AVERROR_EXIT;
  if (whence == AVSEEK_SIZE) {
    auto capabilities = info();
    return capabilities.length_known && capabilities.length <= INT64_MAX
               ? int64_t(capabilities.length)
               : AVERROR(ENOSYS);
  }
  whence &= ~AVSEEK_FORCE;
  KirinoSeekWhence origin;
  if (whence == SEEK_SET)
    origin = KIRINO_SEEK_SET;
  else if (whence == SEEK_CUR)
    origin = KIRINO_SEEK_CUR;
  else if (whence == SEEK_END)
    origin = KIRINO_SEEK_END;
  else
    return AVERROR(EINVAL);
  auto result = reader->seek(offset, origin);
  if (result.status == KIRINO_UNSUPPORTED)
    return AVERROR(ENOSYS);
  if (result.status != KIRINO_OK)
    return AVERROR(EIO);
  cursor = uint64_t(result.actual_offset);
  if (observer)
    (void)observer->seek(cursor);
  return result.actual_offset;
}
} // namespace kirino
