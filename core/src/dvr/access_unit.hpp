// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace kirino::dvr {
class BitReader {
  std::span<const uint8_t> bytes_;
  size_t bit_ = 0;

public:
  explicit BitReader(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  std::optional<uint32_t> read(unsigned count);
  std::optional<uint32_t> ue();
  bool skip(size_t);

  void align() { bit_ = (bit_ + 7) / 8 * 8; }
};

struct AccessProof {
  bool random_access = false;
  uint64_t bootstrap_offset = 0;
};

class CodecProbe {
  struct Parameter {
    bool present = false;
    uint32_t parent = 0;
    uint64_t offset = 0;
  };

  std::array<Parameter, 32> sps_{};
  std::array<Parameter, 256> pps_{};
  std::optional<uint64_t> sequence_, pce_;

public:
  AccessProof inspect(uint8_t stream_type, std::span<const uint8_t> payload, uint64_t pes_offset,
                      uint64_t transport_bootstrap);

  void reset() { *this = CodecProbe{}; }
};

struct PESProbe {
  static constexpr size_t capacity = 264 + 8191;
  std::array<uint8_t, capacity> prefix{};
  size_t stored = 0, received = 0;
  uint64_t offset = 0;
  bool active = false, completed = false;
  std::optional<size_t> expected;
  std::optional<uint64_t> pts;
  size_t payload_offset = 0;
  void begin(uint64_t);
  bool append(std::span<const uint8_t>);
  std::span<const uint8_t> payload() const;
};
} // namespace kirino::dvr
