// SPDX-License-Identifier: MPL-2.0
#include "access_unit.hpp"
#include "transport/pes_timestamp.hpp"
#include <algorithm>

namespace kirino::dvr {
std::optional<uint32_t> BitReader::read(unsigned n) {
  if (n > 32 || bit_ > bytes_.size() * 8 || n > bytes_.size() * 8 - bit_)
    return {};
  uint32_t result = 0;
  while (n--) {
    result = (result << 1) | ((bytes_[bit_ / 8] >> (7 - bit_ % 8)) & 1);
    ++bit_;
  }
  return result;
}

bool BitReader::skip(size_t n) {
  if (bit_ > bytes_.size() * 8 || n > bytes_.size() * 8 - bit_)
    return false;
  bit_ += n;
  return true;
}

std::optional<uint32_t> BitReader::ue() {
  unsigned zeros = 0;
  for (;;) {
    auto bit = read(1);
    if (!bit)
      return {};
    if (*bit)
      break;
    if (++zeros > 31)
      return {};
  }
  auto suffix = read(zeros);
  if (!suffix)
    return {};
  return uint32_t(((uint64_t(1) << zeros) - 1) + *suffix);
}

namespace {
class AVCPrefix {
  // Three unsigned Exp-Golomb values fit in 189 bits with at most 31 leading zeros each.
  std::array<uint8_t, 24> bytes_{};
  size_t size_ = 0;

public:
  explicit AVCPrefix(std::span<const uint8_t> nal) {
    unsigned zeros = 0;
    for (auto byte : nal.subspan(1)) {
      if (size_ == bytes_.size())
        break;
      if (zeros >= 2 && byte == 3) {
        zeros = 0;
        continue;
      }
      bytes_[size_++] = byte;
      zeros = byte == 0 ? zeros + 1 : 0;
    }
  }

  BitReader reader() const { return BitReader(std::span(bytes_).first(size_)); }
};

bool valid_pce(std::span<const uint8_t> frame) {
  BitReader r(frame);
  auto id = r.read(3);
  if (!id || *id != 5 || !r.read(4) || !r.read(2) || !r.read(4))
    return false;
  auto front = r.read(4), side = r.read(4), back = r.read(4), lfe = r.read(2), assoc = r.read(3),
       cc = r.read(4);
  if (!front || !side || !back || !lfe || !assoc || !cc)
    return false;
  auto mono = r.read(1);
  if (!mono || (*mono && !r.read(4)))
    return false;
  auto stereo = r.read(1);
  if (!stereo || (*stereo && !r.read(4)))
    return false;
  auto matrix = r.read(1);
  if (!matrix || (*matrix && !r.read(3)))
    return false;
  const size_t five_bit_elements = size_t(*front) + *side + *back + *cc;
  const size_t four_bit_elements = size_t(*lfe) + *assoc;
  if (!r.skip(five_bit_elements * 5 + four_bit_elements * 4))
    return false;
  r.align();
  auto comment = r.read(8);
  return comment && r.skip(size_t(*comment) * 8);
}
} // namespace

std::optional<uint32_t> avc_sps_id(std::span<const uint8_t> nal) {
  if (nal.empty() || (nal.front() & 31) != 7)
    return {};
  const AVCPrefix prefix(nal);
  auto bits = prefix.reader();
  const auto id = bits.skip(24) ? bits.ue() : std::nullopt;
  return id && *id < 32 ? id : std::nullopt;
}

std::optional<AVCPictureParameterSet> avc_pps_reference(std::span<const uint8_t> nal) {
  if (nal.empty() || (nal.front() & 31) != 8)
    return {};
  const AVCPrefix prefix(nal);
  auto bits = prefix.reader();
  const auto id = bits.ue(), sequence = bits.ue();
  if (!id || !sequence || *id >= 256 || *sequence >= 32)
    return {};
  return AVCPictureParameterSet{*id, *sequence};
}

std::optional<uint32_t> avc_slice_pps_id(std::span<const uint8_t> nal) {
  if (nal.empty() || ((nal.front() & 31) != 1 && (nal.front() & 31) != 5))
    return {};
  const AVCPrefix prefix(nal);
  auto bits = prefix.reader();
  const auto first_macroblock = bits.ue(), type = bits.ue(), id = bits.ue();
  return first_macroblock && type && *type <= 9 && id && *id < 256 ? id : std::nullopt;
}

std::optional<AACFrameProbe::Header> AACFrameProbe::parse(std::span<const uint8_t> bytes) {
  if (bytes.size() < 7 || bytes[0] != 0xff || (bytes[1] & 0xf6) != 0xf0 ||
      ((bytes[2] >> 2) & 15) >= 13 || (bytes[6] & 3))
    return {};
  auto size = size_t((bytes[3] & 3) << 11 | bytes[4] << 3 | bytes[5] >> 5);
  auto header = size_t(bytes[1] & 1 ? 7 : 9);
  if (size <= header || size > 8191)
    return {};
  return Header{size, header,
                uint16_t((bytes[1] & 8) << 8 | (bytes[2] & 0xfd) << 3 | bytes[3] >> 6),
                uint8_t((bytes[2] & 1) << 2 | bytes[3] >> 6)};
}

void AACFrameProbe::accept(const Candidate &frame) {
  if (format_ && *format_ != frame.header.format)
    pce_.reset();
  format_ = frame.header.format;
  if (frame.pce)
    pce_ = frame.context;
  proof_ = frame.header.channels ? AccessProof{true, frame.context}
           : pce_                ? AccessProof{true, std::min(frame.context, *pce_)}
                                 : AccessProof{};
}

void AACFrameProbe::append(std::span<const uint8_t> bytes, AACFragmentContext context) {
  if (epoch_ && *epoch_ != context.timeline_epoch)
    *this = AACFrameProbe{};
  epoch_ = context.timeline_epoch;
  for (auto byte : bytes) {
    if (!stored_ && byte != 0xff) {
      synchronized_ = false;
      candidate_.reset();
      proof_ = {};
      pce_.reset();
      format_.reset();
      continue;
    }
    if (stored_ < origins_.size())
      origins_[stored_] = context;
    frame_[stored_++] = byte;
    if (!header_ && stored_ >= 7) {
      header_ = parse({frame_.data(), stored_});
      if (!header_) {
        synchronized_ = false;
        candidate_.reset();
        proof_ = {};
        pce_.reset();
        format_.reset();
        std::move(frame_.begin() + 1, frame_.begin() + stored_, frame_.begin());
        std::move(origins_.begin() + 1, origins_.begin() + stored_, origins_.begin());
        --stored_;
        continue;
      }
    }
    if (!header_ || stored_ < header_->size)
      continue;
    Candidate current{*header_, std::min(origins_[0].pes_offset, origins_[0].transport_bootstrap),
                      !header_->channels && valid_pce({frame_.data() + header_->header,
                                                       header_->size - header_->header})};
    if (synchronized_ && format_ && *format_ == current.header.format)
      accept(current);
    else if (candidate_ && candidate_->header.format == current.header.format) {
      accept(*candidate_);
      accept(current);
      synchronized_ = true;
    } else {
      if (format_ && *format_ != current.header.format) {
        pce_.reset();
        proof_ = {};
        format_.reset();
      }
      synchronized_ = false;
      candidate_ = current;
    }
    stored_ = 0;
    header_.reset();
  }
}

AccessProof AACFrameProbe::inspectPES(std::span<const uint8_t> bytes, uint64_t context) {
  auto header = parse(bytes);
  if (header && header->size == bytes.size())
    accept({*header, context, !header->channels && valid_pce(bytes.subspan(header->header))});
  return proof_;
}

AccessProof CodecProbe::inspect(uint8_t type, std::span<const uint8_t> bytes, uint64_t offset,
                                uint64_t transport_bootstrap) {
  AccessProof proof;
  const auto context = std::min(offset, transport_bootstrap);
  if (type == 0x0f) {
    return aac_.inspectPES(bytes, context);
  }
  for (size_t i = 0; i + 4 < bytes.size();) {
    if (bytes[i] || bytes[i + 1] || bytes[i + 2] != 1) {
      ++i;
      continue;
    }
    auto at = i + 3;
    auto end = at + 1;
    while (end + 3 <= bytes.size() &&
           !(bytes[end] == 0 && bytes[end + 1] == 0 && bytes[end + 2] == 1))
      ++end;
    if (end + 3 > bytes.size())
      end = bytes.size();
    auto nal = bytes.subspan(at, std::min(size_t(2048), end - at));
    if (type == 0x02) {
      if (nal[0] == 0xb3 && nal.size() >= 8)
        sequence_ = context;
      if (nal[0] == 0 && nal.size() >= 3 && ((nal[2] >> 3) & 7) == 1 && sequence_)
        proof = {true, *sequence_};
    } else if (type == 0x1b && !nal.empty()) {
      switch (nal[0] & 31) {
      case 7: {
        if (const auto id = avc_sps_id(nal))
          sps_[*id] = {true, 0, context};
        break;
      }
      case 8: {
        if (const auto pps = avc_pps_reference(nal))
          pps_[pps->id] = {true, pps->sequence_id, context};
        break;
      }
      case 5: {
        if (const auto id = avc_slice_pps_id(nal)) {
          const auto &pps = pps_[*id];
          if (pps.present && sps_[pps.parent].present)
            proof = {true, std::min(pps.offset, sps_[pps.parent].offset)};
        }
        break;
      }
      default:
        break;
      }
    }
    i = end;
  }
  return proof;
}

void PESProbe::begin(uint64_t at) {
  *this = PESProbe{};
  active = true;
  offset = at;
}

bool PESProbe::append(std::span<const uint8_t> bytes) {
  if (!active || completed)
    return false;
  auto count = std::min(bytes.size(), prefix.size() - stored);
  std::copy_n(bytes.begin(), count, prefix.begin() + stored);
  stored += count;
  if (bytes.size() > SIZE_MAX - received) {
    active = false;
    return false;
  }
  received += bytes.size();
  if (stored < 9)
    return false;
  if (prefix[0] || prefix[1] || prefix[2] != 1 || (prefix[6] & 0xc0) != 0x80) {
    active = false;
    return false;
  }
  auto length = size_t(prefix[4] << 8 | prefix[5]);
  if (length)
    expected = length + 6;
  payload_offset = 9 + prefix[8];
  if (expected && *expected < payload_offset) {
    active = false;
    return false;
  }
  if (stored >= payload_offset && (prefix[7] & 0x80) && prefix[8] >= 5) {
    pts = kirino::transport::read_pes_pts(std::span<const uint8_t, 5>(prefix.data() + 9, 5));
  }
  if (expected && received >= *expected) {
    completed = true;
    return true;
  }
  return false;
}

std::span<const uint8_t> PESProbe::payload() const {
  auto end = std::min(stored, expected.value_or(stored));
  return payload_offset <= end ? std::span(prefix).subspan(payload_offset, end - payload_offset)
                               : std::span<const uint8_t>{};
}
} // namespace kirino::dvr
