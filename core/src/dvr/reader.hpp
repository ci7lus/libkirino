// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "archive.hpp"

struct KirinoDVRReader {
  std::atomic<size_t> references{1};
  KirinoDVR *owner;
  KirinoDVRPosition requested;
  KirinoDVRClockBinding clock;
  uint64_t cursor;
  KirinoDVRReason reason = KIRINO_DVR_AVAILABLE;
  bool cancelled = false, interrupted = false;
  std::shared_ptr<kirino::dvr::Lease> parent_lease, reader_lease;
  KirinoDVRReader(KirinoDVR *, KirinoDVRPosition, KirinoDVRClockBinding);
  ~KirinoDVRReader();
  KirinoReadResult read(uint8_t *, size_t);
  KirinoSeekResult seek(int64_t, KirinoSeekWhence);
  KirinoSourceInfo info() const;
  void cancel();
};
