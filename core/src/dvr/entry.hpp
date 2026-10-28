// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "reader.hpp"

struct KirinoDVRPreparedEntry {
  enum class State { prepared, committed, aborted };
  KirinoDVR *owner;
  State state = State::prepared;
  bool published = false;
  uint64_t control_revision;
  uint64_t boundary_end = UINT64_MAX;
  KirinoSourceID raw_source;
  uint64_t reception, connection_revision;
  std::shared_ptr<kirino::dvr::Lease> lease;
  KirinoDVRPreparedEntryView view{};
  explicit KirinoDVRPreparedEntry(KirinoDVR *);
  ~KirinoDVRPreparedEntry();
};
