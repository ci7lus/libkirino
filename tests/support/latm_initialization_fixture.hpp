// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace latm_fixture {
struct Bits {
  std::vector<uint8_t> bytes;
  size_t count = 0;

  void write(uint32_t value, unsigned width) {
    for (unsigned i = width; i; --i, ++count) {
      if (count % 8 == 0)
        bytes.push_back(0);
      bytes.back() |= uint8_t((value >> (i - 1) & 1) << (7 - count % 8));
    }
  }
};

inline std::vector<uint8_t> raw_data_block(bool surround, std::span<const uint8_t> ancillary,
                                           bool tone) {
  Bits w;
  constexpr std::array<std::array<uint8_t, 2>, 16> order{{{0, 0},
                                                          {1, 0},
                                                          {1, 1},
                                                          {1, 2},
                                                          {1, 3},
                                                          {0, 1},
                                                          {3, 0},
                                                          {3, 1},
                                                          {0, 2},
                                                          {1, 4},
                                                          {1, 5},
                                                          {0, 3},
                                                          {1, 6},
                                                          {0, 4},
                                                          {0, 5},
                                                          {1, 7}}};
  const auto element = [&](uint8_t kind, uint8_t tag) {
    w.write(kind, 3);
    w.write(tag, 4);
    if (kind == 1)
      w.write(0, 1);
    for (unsigned channel = 0; channel < (kind == 1 ? 2u : 1u); ++channel) {
      w.write(tone ? 150 : 0, 8);
      w.write(0, 1);
      w.write(0, 2);
      w.write(0, 1);
      w.write(tone ? 1 : 0, 6);
      w.write(0, 1);
      if (tone) {
        w.write(1, 4);
        w.write(1, 5); // Spectral codebook 1, one band.
        w.write(0, 1); // Zero differential scale factor.
      }
      w.write(0, 1);
      w.write(0, 1);
      w.write(0, 1);
      if (tone)
        w.write(0x10, 5); // Codebook 1 tuple (1, 0, 0, 0).
    }
  };
  if (surround)
    for (const auto &e : order)
      element(e[0], e[1]);
  else
    element(1, 0);
  if (!ancillary.empty()) {
    w.write(4, 3); // data_stream_element
    w.write(0, 4);
    w.write(1, 1); // data_byte_align_flag
    w.write(uint32_t(ancillary.size()), 8);
    while (w.count % 8)
      w.write(0, 1);
    for (auto byte : ancillary)
      w.write(byte, 8);
  }
  w.write(7, 3);
  return w.bytes;
}

inline std::vector<uint8_t> loas(unsigned configuration = 13, bool same = false, bool crc = true,
                                 std::span<const uint8_t> ancillary = {}, bool tone = false) {
  Bits w;
  w.write(same, 1);
  if (!same) {
    w.write(0, 1);
    w.write(1, 1);
    w.write(0, 6);
    w.write(0, 4);
    w.write(0, 3);
    w.write(2, 5);
    w.write(3, 4);
    w.write(configuration, 4);
    w.write(0, 3);
    if (!configuration) {
      w.write(0, 4);
      w.write(1, 2);
      w.write(3, 4);
      w.write(2, 4);
      w.write(0, 4);
      w.write(0, 4);
      w.write(0, 2);
      w.write(0, 3);
      w.write(0, 4);
      w.write(0, 3);
      w.write(0, 1);
      w.write(0, 4);
      w.write(0, 1);
      w.write(1, 4);
      while (w.count % 8)
        w.write(0, 1);
      w.write(0, 8);
    }
    w.write(0, 3);
    w.write(0, 8);
    w.write(0, 1);
    w.write(crc, 1);
    if (crc)
      w.write(0, 8);
  }
  const auto raw = raw_data_block(configuration == 13, ancillary, tone);
  w.write(uint32_t(raw.size()), 8);
  for (auto b : raw)
    w.write(b, 8);
  std::vector<uint8_t> bytes{0x56, uint8_t(0xe0 | w.bytes.size() >> 8), uint8_t(w.bytes.size())};
  bytes.insert(bytes.end(), w.bytes.begin(), w.bytes.end());
  return bytes;
}
} // namespace latm_fixture
