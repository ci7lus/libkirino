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

struct AVCPictureParameterSet {
  uint32_t id, sequence_id;
};

std::optional<uint32_t> avc_sps_id(std::span<const uint8_t> nal);
std::optional<AVCPictureParameterSet> avc_pps_reference(std::span<const uint8_t> nal);
std::optional<uint32_t> avc_slice_pps_id(std::span<const uint8_t> nal);

struct AccessProof {
  bool random_access = false;
  uint64_t bootstrap_offset = 0;
};

struct AACFragmentContext {
  uint64_t pes_offset, transport_bootstrap, timeline_epoch;
};

class AACFrameProbe {
  struct Header {
    size_t size, header;
    uint16_t format;
    uint8_t channels;
  };

  struct Candidate {
    Header header;
    uint64_t context;
    bool pce;
  };

  std::array<uint8_t, 8191> frame_{};
  std::array<AACFragmentContext, 9> origins_{};
  size_t stored_ = 0;
  std::optional<Header> header_;
  std::optional<Candidate> candidate_;
  std::optional<uint64_t> pce_, epoch_;
  std::optional<uint16_t> format_;
  bool synchronized_ = false;
  AccessProof proof_;
  static std::optional<Header> parse(std::span<const uint8_t>);
  void accept(const Candidate &);

public:
  void append(std::span<const uint8_t>, AACFragmentContext);
  AccessProof inspectPES(std::span<const uint8_t>, uint64_t context);

  AccessProof proof() const { return proof_; }
};

class CodecProbe {
  struct Parameter {
    bool present = false;
    uint32_t parent = 0;
    uint64_t offset = 0;
  };

  std::array<Parameter, 32> sps_{};
  std::array<Parameter, 256> pps_{};
  std::optional<uint64_t> sequence_;
  AACFrameProbe aac_;

public:
  void appendAAC(std::span<const uint8_t> bytes, AACFragmentContext context) {
    aac_.append(bytes, context);
  }

  AccessProof aacProof() const { return aac_.proof(); }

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
