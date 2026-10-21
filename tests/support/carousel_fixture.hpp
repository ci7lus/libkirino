// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "broadcast/dsmcc_parser.hpp"
#include "si_fixture.hpp"
#include <array>

namespace carousel_test {
using namespace kirino::broadcast;

void put16(std::vector<std::byte> &v, std::uint16_t n) {
  v.push_back(std::byte(n >> 8u));
  v.push_back(std::byte(n));
}

void put32(std::vector<std::byte> &v, std::uint32_t n) {
  v.push_back(std::byte(n >> 24u));
  v.push_back(std::byte(n >> 16u));
  v.push_back(std::byte(n >> 8u));
  v.push_back(std::byte(n));
}

std::uint32_t crc(std::span<const std::byte> bytes) {
  std::uint32_t value = 0xffffffffu;
  for (const auto byte : bytes) {
    value ^= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(byte)) << 24u;
    for (int bit = 0; bit < 8; ++bit)
      value = (value & 0x80000000u) ? (value << 1u) ^ 0x04c11db7u : value << 1u;
  }
  return value;
}

std::vector<std::byte> section(std::uint8_t table, std::uint16_t message_id,
                               std::uint32_t transaction_or_download,
                               std::span<const std::byte> body, std::uint16_t table_extension,
                               std::uint8_t version, std::uint8_t section_number,
                               std::uint8_t last_section_number = 0) {
  std::vector<std::byte> value{std::byte(table), std::byte{0xb0}, std::byte{0}};
  put16(value, table_extension);
  value.push_back(std::byte(static_cast<unsigned char>((version << 1u) | 1u)));
  value.push_back(std::byte(section_number));
  value.push_back(std::byte(last_section_number));
  value.insert(value.end(), {std::byte{0x11}, std::byte{0x03}});
  put16(value, message_id);
  put32(value, transaction_or_download);
  value.push_back(std::byte{0});
  value.push_back(std::byte{0});
  put16(value, static_cast<std::uint16_t>(body.size()));
  value.insert(value.end(), body.begin(), body.end());
  const auto length = value.size() - 3u + 4u;
  value[1] = std::byte{static_cast<unsigned char>(0xb0u | ((length >> 8u) & 0x0fu))};
  value[2] = std::byte{static_cast<unsigned char>(length)};
  put32(value, crc(value));
  return value;
}

struct ModuleFixture {
  std::uint16_t id = 7;
  std::span<const std::byte> bytes;
  std::uint8_t version = 1;
  std::span<const std::byte> descriptors;
  std::optional<std::uint32_t> declared_size;
};

std::vector<std::byte> dii_multi(std::span<const ModuleFixture> modules, std::uint16_t block_size,
                                 std::span<const std::byte> private_descriptors = {},
                                 std::uint32_t download_id = 0x20000001,
                                 std::uint32_t transaction_id = 0x80000005) {
  std::vector<std::byte> body;
  put32(body, download_id);
  put16(body, block_size);
  body.insert(body.end(), {std::byte{0}, std::byte{0}});
  put32(body, 0);
  put32(body, 1000000);
  put16(body, 2);
  put16(body, 0);
  put16(body, static_cast<std::uint16_t>(modules.size()));
  for (const auto &module : modules) {
    put16(body, module.id);
    put32(body, module.declared_size.value_or(static_cast<std::uint32_t>(module.bytes.size())));
    body.push_back(std::byte(module.version));
    body.push_back(std::byte(static_cast<unsigned char>(module.descriptors.size())));
    body.insert(body.end(), module.descriptors.begin(), module.descriptors.end());
  }
  put16(body, static_cast<std::uint16_t>(private_descriptors.size()));
  body.insert(body.end(), private_descriptors.begin(), private_descriptors.end());
  return section(0x3b, 0x1002, transaction_id, body, static_cast<std::uint16_t>(transaction_id), 0,
                 0);
}

std::vector<std::byte> dii(std::span<const std::byte> module, std::uint16_t block_size,
                           std::uint8_t module_version = 1,
                           std::span<const std::byte> descriptors = {},
                           std::optional<std::uint32_t> declared_size = std::nullopt,
                           std::span<const std::byte> private_descriptors = {},
                           std::uint32_t download_id = 0x20000001,
                           std::uint32_t transaction_id = 0x80000005) {
  const std::array<ModuleFixture, 1> modules{
      {ModuleFixture{7, module, module_version, descriptors, declared_size}}};
  return dii_multi(modules, block_size, private_descriptors, download_id, transaction_id);
}

std::vector<std::byte> ddb(std::uint16_t block, std::span<const std::byte> bytes,
                           std::uint8_t version = 1,
                           std::optional<std::uint8_t> last_section = std::nullopt,
                           std::uint16_t module_id = 7, std::uint32_t download_id = 0x20000001) {
  std::vector<std::byte> body;
  put16(body, module_id);
  body.push_back(std::byte(version));
  body.push_back(std::byte{0});
  put16(body, block);
  body.insert(body.end(), bytes.begin(), bytes.end());
  return section(0x3c, 0x1003, download_id, body, module_id, version & 0x1f,
                 static_cast<std::uint8_t>(block),
                 last_section.value_or(static_cast<std::uint8_t>(block)));
}

std::vector<std::byte> es_section(std::uint8_t data_event, std::uint16_t group,
                                  std::span<const std::byte> descriptors, std::uint8_t version = 1,
                                  std::uint8_t section_number = 0,
                                  std::uint8_t last_section_number = 0) {
  std::vector<std::byte> value{std::byte{0x3d}, std::byte{0xb0}, std::byte{0}};
  value.push_back(std::byte(static_cast<unsigned char>((data_event << 4u) | (group >> 8u))));
  value.push_back(std::byte(static_cast<unsigned char>(group)));
  value.insert(value.end(), {std::byte(static_cast<unsigned char>((version << 1u) | 1u)),
                             std::byte(section_number), std::byte(last_section_number)});
  value.insert(value.end(), descriptors.begin(), descriptors.end());
  const auto length = value.size() - 3u + 4u;
  value[1] = std::byte{static_cast<unsigned char>(0xb0u | ((length >> 8u) & 0x0fu))};
  value[2] = std::byte{static_cast<unsigned char>(length)};
  put32(value, crc(value));
  return value;
}
} // namespace carousel_test
