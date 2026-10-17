// SPDX-License-Identifier: MPL-2.0
#include "io/source_internal.hpp"
extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
}
#include <algorithm>
#include <climits>
#include <cstdio>
#include <new>

namespace kirino {
SourceIO::SourceIO(const KirinoSource &input)
    : source(input), capabilities(input.info(input.context)) {
  source.retain(source.context);
  try {
    watchdog = std::thread([this] { watch(); });
  } catch (...) {
    source.release(source.context);
    throw;
  }
}

SourceIO::~SourceIO() {
  {
    std::lock_guard lock(mutex);
    stopping = true;
    changed.notify_all();
  }
  if (watchdog.joinable())
    watchdog.join();
  source.release(source.context);
}

void SourceIO::set_status(KirinoStatus status) noexcept {
  auto expected = KIRINO_OK;
  terminal.compare_exchange_strong(expected, status);
}

void SourceIO::begin(uint64_t byte_limit, uint32_t milliseconds) {
  std::lock_guard lock(mutex);
  bytes = 0;
  limit = byte_limit;
  deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  ++generation;
  armed = true;
  changed.notify_all();
}

void SourceIO::end() {
  std::lock_guard lock(mutex);
  armed = false;
  ++generation;
  changed.notify_all();
}

void SourceIO::cancel() noexcept {
  terminal.store(KIRINO_CANCELLED);
  changed.notify_all();
  try {
    source.cancel(source.context);
  } catch (...) {
  }
}

void SourceIO::seek_completed() noexcept {
  auto expected = KIRINO_END;
  terminal.compare_exchange_strong(expected, KIRINO_OK);
}

bool SourceIO::interrupted() const noexcept {
  auto s = status();
  return s == KIRINO_CANCELLED || s == KIRINO_LIMIT;
}

void SourceIO::watch() noexcept {
  std::unique_lock lock(mutex);
  while (!stopping) {
    changed.wait(lock, [&] { return stopping || armed; });
    if (stopping)
      break;
    auto current = generation;
    auto due = deadline;
    if (changed.wait_until(lock, due, [&] { return stopping || !armed || generation != current; }))
      continue;
    armed = false;
    set_status(KIRINO_LIMIT);
    lock.unlock();
    try {
      source.cancel(source.context);
    } catch (...) {
    }
    lock.lock();
  }
}

int SourceIO::read(uint8_t *buffer, int capacity) noexcept {
  try {
    for (;;) {
      if (interrupted())
        return AVERROR_EXIT;
      if (bytes >= limit) {
        set_status(KIRINO_LIMIT);
        return AVERROR_EXIT;
      }
      auto count =
          static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(capacity), limit - bytes));
      auto result = source.read(source.context, buffer, count);
      if (interrupted())
        return AVERROR_EXIT;
      if (result.count > count || (result.status != KIRINO_OK && result.count != 0)) {
        set_status(KIRINO_INVALID_DATA);
        return AVERROR_INVALIDDATA;
      }
      if (result.status == KIRINO_AGAIN) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::milliseconds(2), [&] { return interrupted(); });
        continue;
      }
      if (result.status == KIRINO_OK) {
        if (!result.count) {
          set_status(KIRINO_INVALID_DATA);
          return AVERROR_INVALIDDATA;
        }
        bytes += result.count;
        return static_cast<int>(result.count);
      }
      if (result.status == KIRINO_END) {
        if (capabilities.finite) {
          set_status(KIRINO_END);
          return AVERROR_EOF;
        }
        set_status(KIRINO_IO_ERROR);
        return AVERROR(EIO);
      }
      set_status(result.status);
      if (result.status == KIRINO_CANCELLED)
        return AVERROR_EXIT;
      if (result.status == KIRINO_NO_MEMORY)
        return AVERROR(ENOMEM);
      if (result.status == KIRINO_INVALID_DATA)
        return AVERROR_INVALIDDATA;
      return AVERROR(EIO);
    }
  } catch (const std::bad_alloc &) {
    set_status(KIRINO_NO_MEMORY);
    return AVERROR(ENOMEM);
  } catch (...) {
    set_status(KIRINO_IO_ERROR);
    return AVERROR(EIO);
  }
}

int64_t SourceIO::seek(int64_t offset, int whence) noexcept {
  try {
    if (interrupted())
      return AVERROR_EXIT;
    if (whence == AVSEEK_SIZE) {
      return capabilities.length_known && capabilities.length <= INT64_MAX
                 ? static_cast<int64_t>(capabilities.length)
                 : AVERROR(ENOSYS);
    }
    if (!capabilities.seekable || !source.seek)
      return AVERROR(ENOSYS);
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
    auto result = source.seek(source.context, offset, origin);
    if (result.status == KIRINO_UNSUPPORTED)
      return AVERROR(ENOSYS);
    if (result.status != KIRINO_OK || result.actual_offset < 0) {
      set_status(KIRINO_IO_ERROR);
      return AVERROR(EIO);
    }
    if (status() == KIRINO_END)
      terminal.store(KIRINO_OK);
    return result.actual_offset;
  } catch (...) {
    set_status(KIRINO_IO_ERROR);
    return AVERROR(EIO);
  }
}
} // namespace kirino
