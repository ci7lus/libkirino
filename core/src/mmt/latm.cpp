// SPDX-License-Identifier: MPL-2.0
#include "latm.hpp"

namespace kirino::mmt {
namespace {
using Reason = LATMHeaderReason;

struct Failure {
  Reason reason;
};

[[noreturn]] void fail(Reason reason) { throw Failure{reason}; }

struct Reader {
  std::span<const uint8_t> bytes;
  size_t bit = 0;

  uint32_t read(unsigned width) {
    if (width > 32 || bit > bytes.size() * 8 || width > bytes.size() * 8 - bit)
      fail(Reason::incomplete);
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i, ++bit)
      value = value << 1 | (bytes[bit / 8] >> (7 - bit % 8) & 1);
    return value;
  }

  void skip(size_t count) {
    if (bit > bytes.size() * 8 || count > bytes.size() * 8 - bit)
      fail(Reason::incomplete);
    bit += count;
  }
};

void pce(Reader &r, LATMHeader &h) {
  (void)r.read(4);
  if (r.read(2) != 1 || r.read(4) != 3)
    fail(Reason::malformed);
  const auto front = r.read(4), side = r.read(4), back = r.read(4), lfe = r.read(2);
  const auto associated = r.read(3), coupling = r.read(4);
  if (r.read(1))
    (void)r.read(4);
  if (r.read(1))
    (void)r.read(4);
  if (r.read(1)) {
    (void)r.read(2);
    (void)r.read(1);
  }
  std::array<uint16_t, 3> tags{};
  const auto elements = [&](uint32_t count, uint8_t region) {
    for (uint32_t i = 0; i < count; ++i) {
      const uint8_t kind = region == 3 ? 2 : uint8_t(r.read(1));
      const auto tag = uint8_t(r.read(4));
      if (tags[kind] & (1u << tag))
        fail(Reason::malformed);
      tags[kind] |= uint16_t(1u << tag);
      if (h.element_count == h.elements.size())
        fail(Reason::limit);
      h.elements[h.element_count++] = {region, kind, tag};
      h.channels += kind == 1 ? 2 : 1;
      if (h.channels > 24)
        fail(Reason::unsupported);
    }
  };
  elements(front, 0);
  elements(side, 1);
  elements(back, 2);
  elements(lfe, 3);
  for (uint32_t i = 0; i < associated; ++i)
    (void)r.read(4);
  if (coupling || associated)
    fail(Reason::unsupported);
  if (r.bit % 8)
    r.skip(8 - r.bit % 8);
  const size_t comment = r.read(8);
  r.skip(comment * 8);
  if (!h.channels || !front)
    fail(Reason::malformed);
}
} // namespace

LATMHeaderResult inspect_latm_header(std::span<const uint8_t> bytes,
                                     const InitializationWork &work) noexcept {
  LATMHeaderResult out;
  try {
    const auto cancelled = [&] {
      return (work.cancelled && work.cancelled->load()) ||
             (work.is_cancelled && work.is_cancelled(work.cancel_context));
    };
    if (cancelled())
      fail(Reason::cancelled);
    if (std::chrono::steady_clock::now() >= work.deadline)
      fail(Reason::deadline);
    if (bytes.size() > 8194 || bytes.size() > work.max_scan_bytes)
      fail(Reason::limit);
    if (work.consumed_scan_bytes)
      *work.consumed_scan_bytes = bytes.size();
    Reader r{bytes};
    if (r.read(11) != 0x2b7)
      fail(Reason::malformed);
    const size_t length = r.read(13);
    if (length + 3 > bytes.size())
      fail(Reason::incomplete);
    if (length + 3 != bytes.size())
      fail(Reason::malformed);
    if (r.read(1))
      fail(Reason::missing_configuration);
    if (r.read(1))
      fail(Reason::unsupported); // audioMuxVersion.
    if (r.read(1) != 1 || r.read(6) || r.read(4) || r.read(3))
      fail(Reason::unsupported);
    auto &h = out.header;
    h.asc_begin_bit = r.bit;
    if (r.read(5) != 2)
      fail(Reason::unsupported);
    const auto frequency = r.read(4);
    if (frequency == 13 || frequency == 14)
      fail(Reason::malformed);
    if (frequency != 3)
      fail(Reason::unsupported);
    h.channel_configuration = uint8_t(r.read(4));
    if (r.read(1) || r.read(1) || r.read(1))
      fail(Reason::unsupported);
    constexpr std::array<uint8_t, 16> channels{0, 1, 2, 3, 4, 5, 6, 8, 0, 0, 0, 7, 8, 24, 8, 0};
    if (h.channel_configuration == 0)
      pce(r, h);
    else if (!(h.channels = channels[h.channel_configuration]))
      fail(Reason::malformed);
    h.asc_end_bit = r.bit;
    h.sample_rate = 48000;
    h.frame_samples = 1024;
    if (r.read(3))
      fail(Reason::unsupported);
    if (r.read(8) == 0xff)
      fail(Reason::unsupported);
    if (r.read(1))
      fail(Reason::unsupported);
    if (!r.read(1))
      fail(Reason::unsupported);
    h.crc = uint8_t(r.read(8));
    uint32_t part;
    do {
      part = r.read(8);
      h.payload_bytes += part;
      if (h.payload_bytes > 8191)
        fail(Reason::limit);
    } while (part == 255);
    if (!h.payload_bytes)
      fail(Reason::malformed);
    h.payload_begin_bit = r.bit;
    r.skip(h.payload_bytes * 8);
    while (r.bit < bytes.size() * 8)
      if (r.read(1))
        fail(Reason::malformed);
    if (cancelled())
      fail(Reason::cancelled);
    if (std::chrono::steady_clock::now() >= work.deadline)
      fail(Reason::deadline);
    out.reason = Reason::acquired_crc_unverified;
  } catch (const Failure &f) {
    out.reason = f.reason;
  }
  return out;
}
} // namespace kirino::mmt
