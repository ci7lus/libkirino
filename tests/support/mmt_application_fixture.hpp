// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt_evidence_fixture.hpp"
#include "mmt_information_fixture.hpp"
#include "mmt_package_fixture.hpp"
#include <string_view>

namespace mmt_application_fixture {
using input_test::append;
using mmt_fixture::append_u16;
using mmt_fixture::append_u32;
using mmt_fixture::descriptor;
using mmt_package_fixture::Bytes;

inline constexpr uint16_t service_package = 101, other_package = 102;
inline constexpr uint16_t ait_packet = 0xff02, dt_packet = 0xff03, other_dt_packet = 0xff05;
inline constexpr uint16_t data_packet = 0xf340, other_asset_packet = 0xf341,
                          other_package_packet = 0xf342;
inline constexpr uint16_t data_tag = 0x1240, other_asset_tag = 0x1241, other_package_tag = 0x1242;
inline constexpr uint16_t mpt_packet = 0x8000, other_mpt_packet = 0x8001;
inline constexpr uint32_t download_id = 0x1fffffff;
inline constexpr std::string_view http_base = "https://app.example.test/bs4k/";
inline constexpr std::string_view http_path = "ui/index.html?lang=ja&k=%2F";
inline constexpr std::string_view http_url =
    "https://app.example.test/bs4k/ui/index.html?lang=ja&k=%2F";
inline constexpr std::string_view base_directory = "bs4k/";
inline constexpr std::string_view broadcast_path = "ui/index.html";
inline constexpr std::string_view html =
    "<!doctype html><link rel=\"stylesheet\" href=\"theme.css\"><main>BS4K</main>";
inline constexpr std::string_view css = "main{color:#245}";
inline constexpr std::string_view html_sha256 =
    "f8ce369a628d649e703a747b27e07f6a56aa2ecb7761be6a945746aa716d4463";
inline constexpr std::string_view css_sha256 =
    "f84e669c9185de6aaf70c661f91c1c942feebc5c8c2960a507a3dd44ef10bace";

inline Bytes bytes(std::string_view text) { return {text.begin(), text.end()}; }

inline void string8(Bytes &out, std::string_view value) {
  CHECK_LE(value.size(), UINT8_MAX);
  out.push_back(uint8_t(value.size()));
  out.insert(out.end(), value.begin(), value.end());
}

inline Bytes declaration(uint16_t ait = ait_packet, std::optional<uint16_t> dt = {}) {
  Bytes program;
  Bytes payload{0x1f, 0x1f, uint8_t(dt ? 0xf0 : 0xb0), 0};
  append_u16(payload, ait);
  if (dt) {
    payload.push_back(0);
    append_u16(payload, *dt);
  }
  descriptor(program, 0x8034, payload);
  return program;
}

inline constexpr uint16_t event_packet = 0xff04, reference_packet = 0xff06, viewer_packet = 0xff07;

inline Bytes event_declaration() {
  Bytes result;
  descriptor(result, 0x8034,
             {0x1f, 0x1f, 0xb3, 0, 0xff, 2, 40, 0, uint8_t(event_packet >> 8),
              uint8_t(event_packet), 41, 0, uint8_t(reference_packet >> 8),
              uint8_t(reference_packet), 42, 0, uint8_t(viewer_packet >> 8),
              uint8_t(viewer_packet)});
  return result;
}

inline Bytes emt(uint8_t version, uint16_t group, Bytes descriptors, bool current = true) {
  Bytes message{0x80,
                0,
                0,
                0,
                0,
                0xa6,
                0xf0,
                0,
                uint8_t(0xf0 | (group >> 8)),
                uint8_t(group),
                uint8_t(0xc0 | (version << 1) | current),
                0,
                0};
  append(message, descriptors);
  append_u32(message, 0);
  mmt_information_fixture::seal(message);
  return message;
}

inline Bytes event_message(uint8_t version, uint8_t mode = 0, uint64_t time = 0,
                           size_t private_size = 3, bool current = true) {
  Bytes body{0, 0x10, mode};
  mmt_fixture::append_u64(body, time);
  body.insert(body.end(), {1, 7, version});
  body.insert(body.end(), private_size, 0xa5);
  Bytes descriptors;
  append_u16(descriptors, 0xf003);
  append_u16(descriptors, body.size());
  append(descriptors, body);
  return emt(version, 1, descriptors, current);
}

inline Bytes npt_reference(uint8_t version, uint8_t scale = 3, uint64_t utc = uint64_t(200) << 32,
                           uint8_t leap = 0) {
  Bytes body;
  mmt_fixture::append_u64(body, utc);
  mmt_fixture::append_u64(body, uint64_t(10) << 32);
  body.push_back(uint8_t((leap << 6) | (scale << 4) | 0x0f));
  Bytes descriptors;
  descriptor(descriptors, 0x8021, body);
  return emt(version, 0xfff, descriptors);
}

struct DataAsset {
  uint16_t packet, component_tag;
};

inline Bytes mpt(Bytes program, uint8_t version = 8, uint16_t package = service_package,
                 std::initializer_list<DataAsset> assets = {}) {
  auto message = mmt_package_fixture::video_mpt(package, 0xf300, 180000, version);
  message[17] = uint8_t(program.size());
  message[16] = uint8_t(program.size() >> 8);
  message[18] = uint8_t(1 + assets.size());
  message.insert(message.begin() + 18, program.begin(), program.end());
  for (const auto &asset : assets) {
    Bytes descriptors;
    descriptor(descriptors, 0x8011,
               {uint8_t(asset.component_tag >> 8), uint8_t(asset.component_tag)});
    descriptor(descriptors, 0x8020, {0x00, 0x21});
    mmt_fixture::asset(message, asset.packet, "aapp", descriptors);
  }
  mmt_package_fixture::lengths(message);
  return message;
}

inline Bytes application_descriptor(uint8_t label = 0x42, uint8_t flags = 0xe1) {
  Bytes result;
  descriptor(result, 0x8029, {5, 0, 0x10, 1, 1, 1, flags, 0xff, label});
  return result;
}

inline Bytes selector(uint16_t protocol, std::string_view base, uint8_t label = 0x42) {
  Bytes result;
  Bytes payload{uint8_t(protocol >> 8), uint8_t(protocol), label};
  string8(payload, base);
  payload.push_back(0);
  descriptor(result, 0x802a, payload);
  return result;
}

inline Bytes application_descriptors(bool broadcast = false) {
  auto result = application_descriptor();
  append(result, selector(broadcast ? 0x0005 : 0x0003, broadcast ? base_directory : http_base));
  descriptor(result, 0x802b, bytes(broadcast ? broadcast_path : http_path));
  descriptor(result, 0x802c, {1, 0x00, 0x20, 0});
  return result;
}

inline Bytes ait(const Bytes &descriptors, uint8_t version = 31, uint8_t control = 1,
                 bool current = true, uint8_t section_number = 1, uint8_t last_section = 1,
                 const Bytes &common = {}) {
  Bytes message{0x80,
                0,
                0,
                0,
                0,
                0x9c,
                0xf0,
                0,
                0,
                0x11,
                uint8_t(0xc0 | (version << 1) | current),
                section_number,
                last_section};
  append_u16(message, 0xf000 | common.size());
  append(message, common);
  append_u16(message, 0xf000 | (9 + descriptors.size()));
  append_u16(message, 0x1234);
  append_u32(message, 0x01020304);
  message.push_back(control);
  append_u16(message, 0xf000 | descriptors.size());
  append(message, descriptors);
  append_u32(message, 0);
  mmt_information_fixture::seal(message);
  return message;
}

inline Bytes signal(uint32_t sequence, const Bytes &message, uint16_t packet, uint16_t cid = 1,
                    uint8_t fragment = 0, uint8_t address = 1) {
  return mmt_evidence_fixture::compressed(
      cid, 0x60, mmt_fixture::signalling_mmtp(sequence, uint8_t(fragment << 6), message, packet),
      address);
}

inline Bytes dtm(uint8_t table, const Bytes &body, uint8_t version = 3, uint8_t session = 1,
                 uint8_t section = 0, uint8_t last = 0) {
  Bytes message{
      0x80,    3,   0, 0, 0, 0, 0, table, 0xf0, 0, session, 0xff, uint8_t(0xc1 | (version << 1)),
      section, last};
  append(message, body);
  append_u32(message, 0);
  const auto size = message.size() - 7;
  message[5] = uint8_t(size >> 8);
  message[6] = uint8_t(size);
  message[8] |= uint8_t((size - 3) >> 8);
  message[9] = uint8_t(size - 3);
  const auto crc = mmt_information_fixture::crc(std::span(message).subspan(7, size - 4));
  for (size_t i = 0; i < 4; ++i)
    message[message.size() - 4 + i] = uint8_t(crc >> (24 - 8 * i));
  return message;
}

inline Bytes ddmt(uint8_t version = 3, uint8_t session = 1, uint8_t section = 0, uint8_t last = 0,
                  std::string_view base = base_directory, uint16_t node = 1) {
  Bytes body;
  string8(body, base);
  body.push_back(1);
  append_u16(body, node);
  body.push_back(1);
  string8(body, "ui/");
  append_u16(body, 0); // names are carried in the index item
  return dtm(0xa3, body, version, session, section, last);
}

inline void management(Bytes &body, uint32_t mpu, size_t size) {
  append_u32(body, mpu);
  append_u32(body, size);
  body.push_back(0xb0); // uncompressed index item at item ID zero
  append_u16(body, 0);
  body.insert(body.end(), {5, 0x80, 0x35, 2, 0, 1}); // MPU node descriptor
}

inline Bytes damt(uint16_t component_tag, uint32_t mpu, size_t size, uint8_t version = 3,
                  uint8_t session = 1, uint8_t section = 0, uint8_t last = 0) {
  Bytes body;
  append_u32(body, 9);
  append_u16(body, component_tag);
  append_u32(body, download_id);
  body.push_back(1);
  management(body, mpu, size);
  body.push_back(0);
  return dtm(0xa4, body, version, session, section, last);
}

inline void index_record(Bytes &out, uint32_t item, std::string_view name, std::string_view mime,
                         std::string_view contents) {
  append_u32(out, item);
  append_u32(out, contents.size());
  out.push_back(1);
  string8(out, name);
  out.push_back(0); // no optional item checksum
  string8(out, mime);
  out.push_back(0xff); // no compression
}

inline Bytes data_unit(uint16_t packet, uint32_t sequence, uint32_t mpu, uint32_t item,
                       const Bytes &content, uint8_t fragment = 0) {
  Bytes payload;
  append_u16(payload, 10 + content.size());
  payload.insert(payload.end(), {uint8_t(0x20 | (fragment << 1)), 0}); // non-timed MFU
  append_u32(payload, mpu);
  append_u32(payload, item);
  append(payload, content);
  auto wire = mmt_fixture::mmtp_packet(packet, sequence, 0, false, {});
  wire[0] = 2; // extension header
  wire.insert(wire.end(), {0, 0, 0, 8, 0x80, 2, 0, 4});
  append_u32(wire, download_id);
  append(wire, payload);
  return mmt_fixture::tlv_for_mmtp(1, wire);
}

inline Bytes resource_index(std::string_view page) {
  Bytes index;
  append_u16(index, 2);
  index_record(index, 1, "index.html", "text/html", page);
  index_record(index, 2, "theme.css", "text/css", css);
  return index;
}

inline void append_resources(Bytes &stream, uint16_t packet, uint16_t tag, uint16_t dt,
                             uint32_t dt_sequence, std::string_view page, uint32_t mpu = 3,
                             uint32_t unit_sequence = 1, uint8_t version = 3) {
  auto index = resource_index(page);
  append(stream,
         signal(dt_sequence, damt(tag, mpu, index.size() + page.size() + css.size(), version), dt));
  append(stream, data_unit(packet, unit_sequence, mpu, 0, index));
  append(stream, data_unit(packet, unit_sequence + 1, mpu, 1, bytes(page)));
  append(stream, data_unit(packet, unit_sequence + 2, mpu, 2, bytes(css)));
}

inline Bytes type1() {
  auto stream = signal(1,
                       mmt_package_fixture::package_list(
                           1, {{service_package, mpt_packet}, {other_package, other_mpt_packet}}),
                       0);
  append(stream, signal(1,
                        mpt(declaration(ait_packet, dt_packet), 8, service_package,
                            {{data_packet, data_tag}, {other_asset_packet, other_asset_tag}}),
                        mpt_packet));
  append(stream, signal(1, ait(application_descriptors(true)), ait_packet));
  append(stream, signal(1, ddmt(), dt_packet));
  append_resources(stream, data_packet, data_tag, dt_packet, 2, html);
  append_resources(stream, other_asset_packet, other_asset_tag, dt_packet, 3,
                   "<main>Other asset</main>", 4);
  append(stream, signal(1,
                        mpt(declaration(ait_packet + 2, other_dt_packet), 8, other_package,
                            {{other_package_packet, other_package_tag}}),
                        other_mpt_packet));
  append(stream, signal(1, ddmt(), other_dt_packet));
  append_resources(stream, other_package_packet, other_package_tag, other_dt_packet, 2,
                   "<main>Other package</main>", 5);
  input_test::pad_tlv(stream);
  return stream;
}

inline Bytes type2() {
  auto stream = signal(1, mpt(declaration()), mpt_packet);
  append(stream, signal(1, ait(application_descriptors()), ait_packet));
  input_test::pad_tlv(stream);
  return stream;
}
} // namespace mmt_application_fixture
