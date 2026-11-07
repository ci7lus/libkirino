// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "archive.hpp"
#include "remote_cache.hpp"

struct KirinoDVRReader {
  std::atomic<size_t> references{1};
  KirinoDVR *owner = nullptr;
  std::unique_ptr<kirino::dvr::RemoteReader> remote;
  KirinoDVRPosition requested;
  KirinoDVRClockBinding clock;
  uint64_t cursor;
  KirinoDVRReason reason = KIRINO_DVR_AVAILABLE;
  enum class State { prepared, active, aborted };
  State state = State::active;
  bool cancelled = false, interrupted = false;
  std::shared_ptr<kirino::dvr::Lease> parent_lease, reader_lease;
  KirinoDVRReader(KirinoDVR *, KirinoDVRPosition, KirinoDVRClockBinding, bool prepared = false);

  explicit KirinoDVRReader(std::unique_ptr<kirino::dvr::RemoteReader> r) noexcept
      : remote(std::move(r)) {}

  ~KirinoDVRReader();
  KirinoReadResult read(uint8_t *, size_t);
  bool would_wait();
  KirinoSeekResult seek(int64_t, KirinoSeekWhence);
  KirinoSourceInfo info() const;
  void cancel();
};
