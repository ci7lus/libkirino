// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cstdint>
#include <span>

namespace kirino::transport {
struct PacketSink {
  virtual void packet(std::span<const uint8_t>, uint64_t raw_offset, size_t stride) = 0;
  virtual void gap(uint64_t raw_offset) = 0;
  virtual ~PacketSink() = default;
};

class TSFramer {
  std::array<uint8_t, 409> bytes_{};
  size_t size_ = 0, stride_ = 0, skip_ = 0;
  uint64_t front_ = 0, next_ = 0;
  bool started_ = false;
  void pop(size_t);
  void pump(bool, PacketSink &);

public:
  void feed(std::span<const uint8_t>, uint64_t raw_offset, bool eof, PacketSink &);

  void clear() {
    size_ = stride_ = skip_ = 0;
    started_ = false;
  }

  bool has_gap_before(uint64_t offset) const { return started_ && next_ < offset; }

  uint64_t next_offset() const { return next_; }

  size_t stride() const { return stride_; }

  size_t buffered_bytes() const { return size_; }

  size_t input_capacity() const { return (stride_ ? 188 : 409) - size_; }
};
} // namespace kirino::transport
