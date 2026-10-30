// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "kirino/input.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

namespace input_test {
using Bytes = std::vector<uint8_t>;

inline void append(Bytes &to, const Bytes &from) { to.insert(to.end(), from.begin(), from.end()); }

inline Bytes ts(size_t stride = 188, size_t packets = 8) {
  Bytes result;
  for (size_t i = 0; i < packets; ++i) {
    Bytes packet(stride, 0xff);
    size_t p = stride == 192 ? 4 : 0;
    std::fill(packet.begin(), packet.begin() + p, 0);
    packet[p] = 0x47;
    packet[p + 1] = 0x1f;
    packet[p + 2] = 0xff;
    packet[p + 3] = uint8_t(0x10 | (i & 15));
    append(result, packet);
  }
  return result;
}

inline Bytes tlv(uint8_t type, const Bytes &payload) {
  Bytes result{0x7f, type, uint8_t(payload.size() >> 8), uint8_t(payload.size())};
  append(result, payload);
  return result;
}

inline Bytes signalling(uint32_t sequence = 1) {
  return {0x00,
          0x02,
          0x80,
          0,
          0,
          0,
          0,
          0,
          uint8_t(sequence >> 24),
          uint8_t(sequence >> 16),
          uint8_t(sequence >> 8),
          uint8_t(sequence),
          0,
          0,
          0,
          0,
          0,
          0,
          0,
          0,
          0};
}

inline Bytes ipv4(const Bytes &payload) {
  Bytes result(28, 0);
  result[0] = 0x45;
  result[8] = 64;
  result[9] = 17;
  result[12] = 10;
  result[15] = 1;
  result[16] = 10;
  result[19] = 2;
  result[20] = 0x12;
  result[21] = 0x34;
  result[22] = 0x13;
  result[23] = 0x88;
  size_t total = result.size() + payload.size(), udp = 8 + payload.size();
  result[2] = uint8_t(total >> 8);
  result[3] = uint8_t(total);
  result[24] = uint8_t(udp >> 8);
  result[25] = uint8_t(udp);
  append(result, payload);
  return result;
}

inline Bytes ipv6(const Bytes &payload) {
  Bytes result(48, 0);
  result[0] = 0x60;
  result[6] = 17;
  result[7] = 64;
  result[23] = 1;
  result[39] = 2;
  result[40] = 0x12;
  result[41] = 0x34;
  result[42] = 0x13;
  result[43] = 0x88;
  size_t udp = 8 + payload.size();
  result[4] = uint8_t(udp >> 8);
  result[5] = uint8_t(udp);
  result[44] = uint8_t(udp >> 8);
  result[45] = uint8_t(udp);
  append(result, payload);
  return result;
}

inline void seal_udp_checksums(Bytes &packet, bool include_udp = true) {
  const bool v4 = packet[0] >> 4 == 4;
  const size_t header = v4 ? size_t(packet[0] & 15) * 4 : 40;
  CHECK(packet.size() >= header + 8);
  const auto add = [](uint32_t sum, std::span<const uint8_t> bytes) {
    for (size_t i = 0; i < bytes.size(); i += 2)
      sum += uint32_t(bytes[i]) << 8 | (i + 1 < bytes.size() ? bytes[i + 1] : 0);
    return sum;
  };
  const auto finish = [](uint32_t sum) {
    while (sum >> 16)
      sum = (sum & 0xffff) + (sum >> 16);
    return uint16_t(~sum);
  };
  packet[header + 6] = packet[header + 7] = 0;
  if (include_udp) {
    uint32_t sum = uint32_t(packet.size() - header) + 17;
    sum = add(sum, std::span(packet).subspan(v4 ? 12 : 8, v4 ? 8 : 32));
    const auto checksum = finish(add(sum, std::span(packet).subspan(header)));
    const auto encoded = checksum ? checksum : uint16_t(0xffff);
    packet[header + 6] = uint8_t(encoded >> 8);
    packet[header + 7] = uint8_t(encoded);
  }
  if (v4) {
    packet[10] = packet[11] = 0;
    const auto checksum = finish(add(0, std::span(packet).first(header)));
    packet[10] = uint8_t(checksum >> 8);
    packet[11] = uint8_t(checksum);
  }
}

inline Bytes compressed(uint16_t cid, uint8_t type, const Bytes &payload) {
  Bytes result{uint8_t(cid >> 4), uint8_t(cid << 4), type};
  if (type == 0x60) {
    Bytes header(42, 0);
    header[0] = 0x60;
    header[4] = 17;
    header[5] = 64;
    header[21] = 1;
    header[37] = 2;
    header[38] = 0x12;
    header[39] = 0x34;
    header[40] = 0x13;
    header[41] = 0x88;
    append(result, header);
  }
  if (type == 0x20) {
    Bytes header(20, 0);
    header[0] = 0x45;
    header[6] = 64;
    header[7] = 17;
    header[8] = 10;
    header[11] = 1;
    header[12] = 10;
    header[15] = 2;
    header[16] = 0x12;
    header[17] = 0x34;
    header[18] = 0x13;
    header[19] = 0x88;
    append(result, header);
  }
  if (type == 0x21)
    append(result, {0, 7});
  append(result, payload);
  return result;
}

struct Source {
  Bytes bytes;
  size_t cursor = 0, chunk = 65536;
  uint64_t base = 0;
  bool finite = true, seekable = false, blocked = false, oversized = false;
  std::atomic<bool> cancelled{false};
  std::atomic<size_t> references{0}, reads{0}, seeks{0};
  std::mutex mutex;
  std::condition_variable changed;

  explicit Source(Bytes input = {}) : bytes(std::move(input)) {}

  KirinoSource callbacks() {
    return {this,
            [](void *p) {
              auto &s = *static_cast<Source *>(p);
              return KirinoSourceInfo{s.finite, s.seekable, s.finite, s.bytes.size()};
            },
            [](void *p, uint8_t *b, size_t n) {
              auto &s = *static_cast<Source *>(p);
              ++s.reads;
              {
                std::unique_lock lock(s.mutex);
                if (s.blocked)
                  s.changed.wait(lock, [&] { return s.cancelled.load(); });
              }
              if (s.cancelled)
                return KirinoReadResult{KIRINO_CANCELLED, 0, 0};
              if (s.oversized)
                return KirinoReadResult{KIRINO_OK, n + 1, 0};
              if (s.cursor == s.bytes.size())
                return KirinoReadResult{KIRINO_END, 0, 0};
              size_t count = std::min({n, s.chunk, s.bytes.size() - s.cursor});
              uint64_t offset = s.base + s.cursor;
              std::memcpy(b, s.bytes.data() + s.cursor, count);
              s.cursor += count;
              return KirinoReadResult{KIRINO_OK, count, offset};
            },
            [](void *p, int64_t off, KirinoSeekWhence whence) {
              auto &s = *static_cast<Source *>(p);
              ++s.seeks;
              if (!s.seekable)
                return KirinoSeekResult{KIRINO_UNSUPPORTED, -1};
              int64_t base = whence == KIRINO_SEEK_SET   ? 0
                             : whence == KIRINO_SEEK_CUR ? int64_t(s.cursor)
                                                         : int64_t(s.bytes.size());
              if (off < -base || off > int64_t(s.bytes.size()) - base)
                return KirinoSeekResult{KIRINO_INVALID_DATA, -1};
              s.cursor = size_t(base + off);
              return KirinoSeekResult{KIRINO_OK, base + off};
            },
            [](void *p) {
              auto &s = *static_cast<Source *>(p);
              s.cancelled = true;
              s.changed.notify_all();
            },
            [](void *p) { ++static_cast<Source *>(p)->references; },
            [](void *p) { --static_cast<Source *>(p)->references; }};
  }
};

struct Input {
  KirinoInput *handle = nullptr;

  explicit Input(Source &source, const KirinoInputConfig *config = nullptr) {
    auto callbacks = source.callbacks();
    CHECK_EQ(kirino_input_create(&callbacks, config, &handle), KIRINO_OK);
  }

  ~Input() { kirino_input_release(handle); }

  KirinoInputInfo info() const {
    KirinoInputInfo v{};
    kirino_input_info(handle, &v);
    return v;
  }
};

inline void pad_tlv(Bytes &input) { append(input, tlv(0xff, {0xff, 0xff})); }
} // namespace input_test
