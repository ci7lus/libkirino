// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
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

class TSWriter {
  FileOps ops_;
  FILE *stream_ = nullptr;

public:
  uint64_t written = 0;
  bool created = false;

  explicit TSWriter(FileOps ops) : ops_(ops) {}

  ~TSWriter();
  int open(const char *);
  int write(std::span<const uint8_t>, const std::atomic<bool> &cancelled);
  void finish(KirinoTSWriteResultView &, bool synchronize);
};
} // namespace kirino::dvr
