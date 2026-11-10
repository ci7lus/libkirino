// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <span>
#include <sys/types.h>

namespace kirino::dvr {
struct FileOps {
  void *context = nullptr;
  int (*open)(void *, const char *, int, mode_t);
  ssize_t (*write)(void *, int, const void *, size_t);
  int (*flush)(void *, FILE *);
  int (*close)(void *, FILE *);
  int (*sync)(void *, int);
  static FileOps system();
};

// Finds the end of the last whole TLV packet in a byte stream. A byte that is
// not a packet start stops the count, leaving the valid prefix.
class TLVPacketEnd {
  uint64_t position_ = 0, packet_end_ = 0;
  std::array<uint8_t, 4> header_{};
  size_t have_ = 0;
  bool lost_ = false;

public:
  uint64_t complete = 0;

  void feed(std::span<const uint8_t> bytes) {
    while (!bytes.empty() && !lost_) {
      if (have_ < header_.size()) {
        header_[have_++] = bytes.front();
        bytes = bytes.subspan(1);
        ++position_;
        if (have_ == header_.size()) {
          if (header_[0] != 0x7f) {
            lost_ = true;
            return;
          }
          packet_end_ = position_ + (uint64_t(header_[2]) << 8 | header_[3]);
          if (position_ == packet_end_) {
            complete = position_;
            have_ = 0;
          }
        }
        continue;
      }
      const auto count = size_t(std::min<uint64_t>(bytes.size(), packet_end_ - position_));
      bytes = bytes.subspan(count);
      position_ += count;
      if (position_ == packet_end_) {
        complete = position_;
        have_ = 0;
      }
    }
  }
};

class TSWriter {
  FileOps ops_;
  FILE *stream_ = nullptr;
  TLVPacketEnd tlv_end_;

public:
  uint64_t written = 0;
  bool created = false;
  bool tlv = false;

  explicit TSWriter(FileOps ops) : ops_(ops) {}

  ~TSWriter();
  int open(const char *);
  int write(std::span<const uint8_t>, const std::atomic<bool> &cancelled);
  void finish(KirinoTSWriteResultView &, bool synchronize);
};
} // namespace kirino::dvr
