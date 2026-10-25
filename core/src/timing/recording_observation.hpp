// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "timing/timestamp_domain.hpp"
#include <array>
#include <cstdint>
#include <limits>
#include <optional>

namespace kirino::timing {
struct StreamObservation {
  std::optional<time::TimestampNormalizer> normalizer;
  uint16_t service = 0;
  bool seen = false, complete_times = true;
  int64_t first = INT64_MAX, last_end = INT64_MIN, previous_dts = INT64_MIN;
  int64_t first_physical_offset = -1, last_physical_offset = -1;
  uint64_t native_epoch = 0;
};

struct RecordingObservation {
  struct Member {
    int pid = -1, codec = 0, kind = 0, numerator = 0, denominator = 0;
    bool operator==(const Member &) const = default;

    bool operator<(const Member &other) const { return pid < other.pid; }
  };

  struct RetainedMember {
    Member identity;
    std::optional<int64_t> end;
  };

  std::array<RetainedMember, 256> retained_members{};
  size_t retained_member_count = 0;
  std::optional<int64_t> head_first;
  std::array<Member, 256> members{};
  size_t member_count = 0;
  std::array<StreamObservation, 256> streams;
  uint16_t service = 0;
  int pcr_pid = -1;
  bool discontinuous = false, invalid = false, sought = false, media_ended = false,
       membership_changed = false;
  uint64_t revision = 0;
};
} // namespace kirino::timing
