// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "mmt_fixture.hpp"
#include <memory_resource>
#include <span>

namespace mmt_information_fixture {
inline uint32_t crc(std::span<const uint8_t> bytes) {
  uint32_t value = 0xffffffff;
  for (const auto byte : bytes) {
    value ^= uint32_t(byte) << 24;
    for (unsigned bit = 0; bit < 8; ++bit)
      value = (value << 1) ^ (value & 0x80000000 ? 0x04c11db7 : 0);
  }
  return value;
}

inline void seal(std::vector<uint8_t> &message) {
  constexpr size_t header = 5;
  CHECK(message.size() >= header + 3 + 4);
  const auto size = message.size() - header;
  CHECK(size <= UINT16_MAX && size - 3 <= 4093);
  message[3] = uint8_t(size >> 8);
  message[4] = uint8_t(size);
  message[header + 1] = uint8_t((message[header + 1] & 0xf0) | ((size - 3) >> 8));
  message[header + 2] = uint8_t(size - 3);
  const auto checksum = crc(std::span(message).subspan(header, size - 4));
  for (size_t i = 0; i < 4; ++i)
    message[message.size() - 4 + i] = uint8_t(checksum >> (24 - 8 * i));
  CHECK_EQ(crc(std::span(message).subspan(header)), 0u);
}

class RequestedBytes final : public std::pmr::memory_resource {
  size_t bytes_ = 0;
  static constexpr size_t limit = 256 * 1024;

  void *do_allocate(size_t bytes, size_t alignment) override {
    if (bytes > limit - bytes_)
      throw std::bad_alloc{};
    auto *result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    bytes_ += bytes;
    return result;
  }

  void do_deallocate(void *pointer, size_t bytes, size_t alignment) override {
    bytes_ -= bytes;
    std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
  }

  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
    return this == &other;
  }

public:
  size_t bytes() const { return bytes_; }
};

} // namespace mmt_information_fixture
