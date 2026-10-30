// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "input/input_internal.hpp"
#include <array>
#include <kirino/analysis.h>
#include <memory>

namespace kirino {
class TSObserver;

namespace analysis {
struct TSState;
}

class SourceIO {
public:
  explicit SourceIO(const KirinoSource &);
  ~SourceIO();
  void begin(uint64_t, uint32_t);
  void end();
  void begin_byte_seek(uint64_t, uint32_t);
  void end_byte_seek();

  bool full_resource_coordinates() const noexcept { return linear && origin == 0; }

  uint64_t logical_position() const noexcept { return logical_cursor; }

  KirinoStatus last_seek_status() const noexcept { return seek_status; }

  uint64_t seek_count() const noexcept { return seeks; }

  uint64_t read_count() const noexcept { return reader->read_count(); }

  uint64_t byte_count() const noexcept { return reader->byte_count(); }

  ReadLimit limit_reason() const noexcept { return reader->limit_reason(); }

  void suspend_deadline(bool);
  void cancel() noexcept;
  void seek_completed() noexcept;
  int read(uint8_t *, int) noexcept;
  int64_t seek(int64_t, int) noexcept;
  bool interrupted() const noexcept;
  KirinoStatus status() const noexcept;
  KirinoSourceInfo info() const noexcept;
  void set_status(KirinoStatus) noexcept;
  void attach(const KirinoSource &, KirinoAnalysis *, uint64_t first_offset,
              bool shared_budget = false,
              std::optional<KirinoServiceSelector> playback_selection = std::nullopt);
  int64_t physical_position(int64_t logical) const noexcept;
  bool whole_resource_read() const noexcept;

  uint64_t physical_cursor() const noexcept { return cursor; }

  analysis::TSState *programs() const noexcept;

  KirinoSource original_source() const noexcept { return original; }

private:
  KirinoSource original;
  std::unique_ptr<InputReader> reader;
  std::unique_ptr<TSObserver> observer;
  uint64_t cursor = 0;
  uint64_t origin = 0, logical_cursor = 0;
  bool linear = true, byte_budget = false;
  KirinoStatus seek_status = KIRINO_OK;
  uint64_t seeks = 0;

  struct Mapping {
    uint64_t logical, physical, size;
  };

  std::array<Mapping, 256> mappings{};
  size_t mapping_head = 0, mapping_count = 0;
  void remember(uint64_t logical, uint64_t physical, size_t count) noexcept;
};
} // namespace kirino
