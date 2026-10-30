// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt_fixture.hpp"

namespace mmt_package_fixture {
using Bytes = std::vector<uint8_t>;

struct Package {
  uint16_t id, mpt_packet;
};

inline Bytes pa(const Bytes &table) {
  Bytes result{0, 0, 0};
  mmt_fixture::append_u32(result, table.size() + 1);
  result.push_back(0);
  result.insert(result.end(), table.begin(), table.end());
  return result;
}

inline void lengths(Bytes &message) {
  const auto pa_length = message.size() - 7, table_length = message.size() - 12;
  for (size_t i = 0; i < 4; ++i)
    message[3 + i] = uint8_t(pa_length >> (24 - i * 8));
  message[10] = uint8_t(table_length >> 8);
  message[11] = uint8_t(table_length);
}

inline Bytes package_list(uint8_t version, std::initializer_list<Package> packages) {
  Bytes body{uint8_t(packages.size())};
  for (const auto &package : packages) {
    body.push_back(2);
    mmt_fixture::append_u16(body, package.id);
    body.push_back(0);
    mmt_fixture::append_u16(body, package.mpt_packet);
  }
  body.push_back(0);
  Bytes table{0x80, version};
  mmt_fixture::append_u16(table, body.size());
  table.insert(table.end(), body.begin(), body.end());
  return pa(table);
}

inline Bytes video_mpt(uint16_t package, uint16_t media_packet = 0xf300,
                       uint32_t timescale = 180000, uint8_t version = 8,
                       uint32_t timing_count = 1) {
  Bytes descriptors;
  mmt_fixture::descriptor(descriptors, 0x8011, {0, 0});
  for (uint32_t sequence = 1; sequence <= timing_count; ++sequence)
    mmt_fixture::timing_descriptors(descriptors, sequence, timescale);
  Bytes body{0xfc, 2};
  mmt_fixture::append_u16(body, package);
  mmt_fixture::append_u16(body, 0);
  body.push_back(1);
  mmt_fixture::asset(body, media_packet, "hev1", descriptors);
  Bytes table{0x20, version};
  mmt_fixture::append_u16(table, body.size());
  table.insert(table.end(), body.begin(), body.end());
  return pa(table);
}

inline Bytes empty_mpt(uint16_t package, uint8_t version = 8) {
  Bytes body{0xfc, 2};
  mmt_fixture::append_u16(body, package);
  body.insert(body.end(), {0, 0, 0});
  Bytes table{0x20, version};
  mmt_fixture::append_u16(table, body.size());
  table.insert(table.end(), body.begin(), body.end());
  return pa(table);
}

inline Bytes wire(uint32_t sequence, const Bytes &message, uint16_t packet = 0) {
  auto result = mmt_fixture::signalling_tlv(sequence, 0, message, packet);
  const auto end = mmt_fixture::tlv(0xff, {0xff, 0xff});
  result.insert(result.end(), end.begin(), end.end());
  return result;
}

struct Advertisement {
  Bytes package, location;
};

inline Bytes advertised_packages(uint8_t version, const std::vector<Advertisement> &packages) {
  Bytes body{uint8_t(packages.size())};
  for (const auto &package : packages) {
    body.push_back(uint8_t(package.package.size()));
    body.insert(body.end(), package.package.begin(), package.package.end());
    body.insert(body.end(), package.location.begin(), package.location.end());
  }
  body.push_back(0);
  Bytes table{0x80, version};
  mmt_fixture::append_u16(table, body.size());
  table.insert(table.end(), body.begin(), body.end());
  return pa(table);
}

inline Bytes full_package_video_mpt(const Bytes &package, uint16_t media_packet = 0xf300) {
  auto message = video_mpt(101, media_packet);
  message[13] = uint8_t(package.size());
  message.erase(message.begin() + 14, message.begin() + 16);
  message.insert(message.begin() + 14, package.begin(), package.end());
  lengths(message);
  return message;
}

inline Bytes foreign_location(uint8_t type, uint8_t source, uint16_t packet = 0x8000) {
  const size_t width = type == 1 ? 4 : 16;
  Bytes location(1 + 2 * width + 4);
  location[0] = type;
  location[1] = source;
  location[1 + width] = type == 1 ? 239 : 0xff;
  location[1 + 2 * width] = 0x56;
  location[2 + 2 * width] = 0x78;
  location[3 + 2 * width] = uint8_t(packet >> 8);
  location[4 + 2 * width] = uint8_t(packet);
  return location;
}
} // namespace mmt_package_fixture
