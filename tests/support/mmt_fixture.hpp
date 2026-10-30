// SPDX-License-Identifier: MIT
// Copyright (c) 2026 huggy
// Generated from libaribtlv 91bafe32479141c660a334cc03aed1f9869a18a5.
// License: licenses/libaribtlv.txt.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace mmt_fixture {

inline std::vector<std::uint8_t> mmtp_signalling(const std::uint16_t packet_id,
                                                 const std::uint32_t sequence) {
  return {
      0x00,
      0x02,
      static_cast<std::uint8_t>(packet_id >> 8U),
      static_cast<std::uint8_t>(packet_id),
      0,
      0,
      0,
      0,
      static_cast<std::uint8_t>(sequence >> 24U),
      static_cast<std::uint8_t>(sequence >> 16U),
      static_cast<std::uint8_t>(sequence >> 8U),
      static_cast<std::uint8_t>(sequence),
      0x00,
      0x00,
      0x00,
      0x00,
  };
}

inline std::vector<std::uint8_t> compressed(const std::uint16_t context_id,
                                            const std::uint16_t packet_id,
                                            const std::uint32_t sequence) {
  auto mmtp = mmtp_signalling(packet_id, sequence);
  std::vector<std::uint8_t> result{
      static_cast<std::uint8_t>((context_id << 4U) >> 8U),
      static_cast<std::uint8_t>(context_id << 4U),
      0x61,
  };
  result.insert(result.end(), mmtp.begin(), mmtp.end());
  return result;
}

inline std::vector<std::uint8_t> tlv(const std::uint8_t type,
                                     const std::vector<std::uint8_t> &payload) {
  std::vector<std::uint8_t> result{
      0x7f,
      type,
      static_cast<std::uint8_t>(payload.size() >> 8U),
      static_cast<std::uint8_t>(payload.size()),
  };
  result.insert(result.end(), payload.begin(), payload.end());
  return result;
}

inline std::vector<std::uint8_t> stream_for_contexts(const std::uint16_t first,
                                                     const std::uint16_t second) {
  auto result = tlv(0x03, compressed(first, 0x8000, 1));
  const auto tail = tlv(0x03, compressed(second, 0x8000, 1));
  result.insert(result.end(), tail.begin(), tail.end());
  return result;
}

inline void append_u16(std::vector<std::uint8_t> &value, const std::size_t number) {
  value.push_back(static_cast<std::uint8_t>(number >> 8U));
  value.push_back(static_cast<std::uint8_t>(number));
}

inline void append_u32(std::vector<std::uint8_t> &value, const std::size_t number) {
  value.push_back(static_cast<std::uint8_t>(number >> 24U));
  value.push_back(static_cast<std::uint8_t>(number >> 16U));
  value.push_back(static_cast<std::uint8_t>(number >> 8U));
  value.push_back(static_cast<std::uint8_t>(number));
}

inline void descriptor(std::vector<std::uint8_t> &value, const std::uint16_t tag,
                       const std::vector<std::uint8_t> &payload) {
  append_u16(value, tag);
  value.push_back(static_cast<std::uint8_t>(payload.size()));
  value.insert(value.end(), payload.begin(), payload.end());
}

inline void append_u64(std::vector<std::uint8_t> &value, const std::uint64_t number) {
  append_u32(value, static_cast<std::uint32_t>(number >> 32U));
  append_u32(value, static_cast<std::uint32_t>(number));
}

inline void timing_descriptors(std::vector<std::uint8_t> &value, const std::uint32_t mpu_sequence,
                               const std::uint32_t timescale, const std::uint8_t au_count = 1,
                               const std::uint64_t mpu_presentation_time = 100ULL << 32U,
                               const std::uint8_t leap_indicator = 0,
                               const bool declared_timescale = true) {
  std::vector<std::uint8_t> timestamp;
  append_u32(timestamp, mpu_sequence);
  append_u64(timestamp, mpu_presentation_time);
  descriptor(value, 0x0001, timestamp);

  std::vector<std::uint8_t> extended{std::uint8_t(declared_timescale ? 0x03 : 0x02)};
  if (declared_timescale)
    append_u32(extended, timescale);
  append_u16(extended, 3000);
  append_u32(extended, mpu_sequence);
  extended.push_back(static_cast<std::uint8_t>(leap_indicator << 6U));
  append_u16(extended, 0);
  extended.push_back(au_count);
  for (std::uint16_t index = 0; index < au_count; ++index)
    append_u16(extended, 0);
  descriptor(value, 0x8026, extended);
}

inline void asset(std::vector<std::uint8_t> &body, const std::uint16_t packet_id,
                  const std::string &type, const std::vector<std::uint8_t> &descriptors) {
  body.push_back(0);
  append_u32(body, 0);
  body.push_back(2);
  append_u16(body, packet_id);
  body.insert(body.end(), type.begin(), type.end());
  body.push_back(0xfe);
  body.push_back(1);
  body.push_back(0);
  append_u16(body, packet_id);
  append_u16(body, descriptors.size());
  body.insert(body.end(), descriptors.begin(), descriptors.end());
}

inline std::vector<std::uint8_t> layout_configuration_table() {
  std::vector<std::uint8_t> body{
      1,       // number_of_loop
      2, 0, 2, // layout 2, main device, two regions
      0, 0, 0, 100, 100, 0, 1, 10, 20, 90, 80, 3,
  };
  descriptor(body, 0x8abc, {0xde, 0xad});
  descriptor(body, 0x8002, {0x12, 0x34, 0x56});
  std::vector<std::uint8_t> table{0x81, 7};
  append_u16(table, body.size());
  table.insert(table.end(), body.begin(), body.end());
  return table;
}

inline std::vector<std::uint8_t> discovery_message() {
  std::vector<std::uint8_t> program_descriptors;
  descriptor(program_descriptors, 0x8034,
             {0x1f, 0x1f, 0xf1, 0x00, 0xff, 0x02, 0x00, 0xff, 0x03, 40, 0x00, 0xff, 0x04});

  std::vector<std::uint8_t> video_descriptors;
  descriptor(video_descriptors, 0x8011, {0x00, 0x00});
  descriptor(video_descriptors, 0x8abc, {0xde, 0xad, 0xbe});
  descriptor(video_descriptors, 0x8010, {0, 0, 0, 0, 0, 'j', 'p', 'n'});
  descriptor(video_descriptors, 0x8003, {0, 0, 0, 1, 2, 1, 0, 0, 0, 0, 2, 3, 4, 2, 0xaa, 0xbb});
  timing_descriptors(video_descriptors, 1, 180000);

  std::vector<std::uint8_t> audio_descriptors;
  descriptor(audio_descriptors, 0x8011, {0x01, 0x10});
  descriptor(audio_descriptors, 0x8014, {0xf3, 0x03, 0x01, 0x10, 0x11, 0xff, 0x5f, 'j', 'p', 'n'});
  timing_descriptors(audio_descriptors, 1, 180000, 2);

  std::vector<std::uint8_t> subtitle_descriptors;
  descriptor(subtitle_descriptors, 0x8011, {0x12, 0x30});
  descriptor(subtitle_descriptors, 0x8020,
             {0x00, 0x20, 0x30, 0x08, 'j',  'p',  'n',  0x02, 0x2a, 0x10, 0x00, 0x00,
              0x00, 0x05, 0x00, 0x00, 0x00, 0x64, 0x80, 0x00, 0x00, 0x00, 0x7f});

  std::vector<std::uint8_t> application_descriptors;
  descriptor(application_descriptors, 0x8011, {0x12, 0x40});
  descriptor(application_descriptors, 0x8003, {0, 0, 0, 9, 2, 1, 0});

  std::vector<std::uint8_t> mpt_body{0xfc, 2, 0x00, 0x65};
  append_u16(mpt_body, program_descriptors.size());
  mpt_body.insert(mpt_body.end(), program_descriptors.begin(), program_descriptors.end());
  mpt_body.push_back(4);
  asset(mpt_body, 0xf300, "hev1", video_descriptors);
  asset(mpt_body, 0xf310, "mp4a", audio_descriptors);
  asset(mpt_body, 0xf330, "stpp", subtitle_descriptors);
  asset(mpt_body, 0xf340, "aapp", application_descriptors);
  std::vector<std::uint8_t> mpt{0x20, 8};
  append_u16(mpt, mpt_body.size());
  mpt.insert(mpt.end(), mpt_body.begin(), mpt_body.end());

  const auto lct = layout_configuration_table();
  std::vector<std::uint8_t> pa{0x00, 0x00, 0x00};
  append_u32(pa, 1 + lct.size() + mpt.size());
  pa.push_back(0);
  pa.insert(pa.end(), lct.begin(), lct.end());
  pa.insert(pa.end(), mpt.begin(), mpt.end());
  return pa;
}

inline std::vector<std::uint8_t>
video_discovery_message(const std::optional<std::uint32_t> mpu_sequence,
                        const std::uint64_t anchor = 100ULL << 32U) {
  std::vector<std::uint8_t> descriptors;
  descriptor(descriptors, 0x8011, {0x00, 0x00});
  descriptor(descriptors, 0x8010, {0, 0, 0, 0, 0, 'j', 'p', 'n'});
  if (mpu_sequence.has_value()) {
    timing_descriptors(descriptors, *mpu_sequence, 180000, 1, anchor);
  }

  std::vector<std::uint8_t> mpt_body{0xfc, 2, 0x00, 0x65, 0x00, 0x00, 1};
  asset(mpt_body, 0xf300, "hev1", descriptors);
  std::vector<std::uint8_t> mpt{0x20, 8};
  append_u16(mpt, mpt_body.size());
  mpt.insert(mpt.end(), mpt_body.begin(), mpt_body.end());

  std::vector<std::uint8_t> pa{0x00, 0x00, 0x00};
  append_u32(pa, 1 + mpt.size());
  pa.push_back(0);
  pa.insert(pa.end(), mpt.begin(), mpt.end());
  return pa;
}

inline std::vector<std::uint8_t> data_transmission_message() {
  std::vector<std::uint8_t> table{0xa3, 0x00, 0x00, 0x2a, 0xff, 0xc9, 0x00, 0x00, 0x01, '/', 0x00};
  append_u32(table, 0);
  const auto section_length = table.size() - 3;
  table[1] = static_cast<std::uint8_t>(0xf0U | (section_length >> 8U));
  table[2] = static_cast<std::uint8_t>(section_length);
  std::vector<std::uint8_t> message{0x80, 0x03, 0x00};
  append_u32(message, table.size());
  message.insert(message.end(), table.begin(), table.end());
  return message;
}

inline std::vector<std::uint8_t> signalling_mmtp(const std::uint32_t sequence,
                                                 const std::uint8_t flags,
                                                 const std::vector<std::uint8_t> &body,
                                                 const std::uint16_t packet_id = 0xff02) {
  auto mmtp = mmtp_signalling(packet_id, 1);
  mmtp.resize(12);
  mmtp[8] = static_cast<std::uint8_t>(sequence >> 24U);
  mmtp[9] = static_cast<std::uint8_t>(sequence >> 16U);
  mmtp[10] = static_cast<std::uint8_t>(sequence >> 8U);
  mmtp[11] = static_cast<std::uint8_t>(sequence);
  mmtp.push_back(flags);
  mmtp.push_back(0);
  mmtp.insert(mmtp.end(), body.begin(), body.end());
  return mmtp;
}

inline std::vector<std::uint8_t> discovery_stream() {
  const auto pa = discovery_message();
  const auto mmtp = signalling_mmtp(1, 0, pa);
  std::vector<std::uint8_t> compressed_payload{0x00, 0x10, 0x61};
  compressed_payload.insert(compressed_payload.end(), mmtp.begin(), mmtp.end());
  const auto packet = tlv(0x03, compressed_payload);
  auto stream = packet;
  stream.insert(stream.end(), packet.begin(), packet.end());
  return stream;
}

inline std::vector<std::uint8_t> signalling_tlv(const std::uint32_t sequence,
                                                const std::uint8_t flags,
                                                const std::vector<std::uint8_t> &body,
                                                const std::uint16_t packet_id = 0xff02) {
  const auto mmtp = signalling_mmtp(sequence, flags, body, packet_id);
  std::vector<std::uint8_t> compressed_payload{0x00, 0x10, 0x61};
  compressed_payload.insert(compressed_payload.end(), mmtp.begin(), mmtp.end());
  return tlv(0x03, compressed_payload);
}

inline std::vector<std::uint8_t> mh_eit_message() {
  const std::string title = "録画された番組";
  const std::string description = "番組概要";
  std::vector<std::uint8_t> short_event{'j', 'p', 'n', static_cast<std::uint8_t>(title.size())};
  short_event.insert(short_event.end(), title.begin(), title.end());
  append_u16(short_event, description.size());
  short_event.insert(short_event.end(), description.begin(), description.end());

  std::vector<std::uint8_t> descriptors;
  append_u16(descriptors, 0xf001);
  append_u16(descriptors, short_event.size());
  descriptors.insert(descriptors.end(), short_event.begin(), short_event.end());

  std::vector<std::uint8_t> extended{0x00, 'j', 'p', 'n'};
  std::vector<std::uint8_t> extended_items{0x04, 'C', 'a', 's', 't'};
  append_u16(extended_items, 5);
  extended_items.insert(extended_items.end(), {'A', 'l', 'i', 'c', 'e'});
  append_u16(extended, extended_items.size());
  extended.insert(extended.end(), extended_items.begin(), extended_items.end());
  append_u16(extended, 4);
  extended.insert(extended.end(), {'M', 'o', 'r', 'e'});
  append_u16(descriptors, 0xf002);
  append_u16(descriptors, extended.size());
  descriptors.insert(descriptors.end(), extended.begin(), extended.end());
  descriptor(descriptors, 0x8012, {0x12, 0x34});
  descriptor(descriptors, 0x8013, {'J', 'P', 'N', 0x04});
  descriptor(descriptors, 0x8014,
             {0x03, 0x03, 0x00, 0x10, 0x11, 0xff, 0x4e, 'j', 'p', 'n', 'M', 'a', 'i', 'n'});
  descriptor(descriptors, 0x8016,
             {0x12, 0x34, 0x25, 0x9e, 0x8c, 0x00, 0x10, 0x0c, 'S', 'e', 'r', 'i', 'e', 's'});

  std::vector<std::uint8_t> section{
      0x8b,
      0xf0,
      0x00,
      0x00,
      0x65, // service_id 101
      0xc7, // version 3, current_next=1
      0x00,
      0x01,
      0x00,
      0x0b, // tlv_stream_id 11
      0x00,
      0x04, // original_network_id 4
      0x01,
      0x8b,
      0x12,
      0x34,
      0xc0,
      0x79,
      0x12,
      0x45,
      0x00, // 1993-10-13 12:45:00 JST
      0x01,
      0x45,
      0x30,
      static_cast<std::uint8_t>(0x80U | (descriptors.size() >> 8U)),
      static_cast<std::uint8_t>(descriptors.size()),
  };
  section.insert(section.end(), descriptors.begin(), descriptors.end());
  append_u32(section, 0);
  const auto section_length = section.size() - 3;
  section[1] = static_cast<std::uint8_t>(0xf0U | (section_length >> 8U));
  section[2] = static_cast<std::uint8_t>(section_length);

  std::vector<std::uint8_t> message{0x80, 0x00, 0x00};
  append_u16(message, section.size());
  message.insert(message.end(), section.begin(), section.end());
  return message;
}

inline std::vector<std::uint8_t> mh_sdt_message() {
  std::vector<std::uint8_t> service_descriptor{0x01, 0x03, 'N', 'H', 'K', 0x03, 'B', 'S', '4'};
  std::vector<std::uint8_t> descriptors;
  descriptor(descriptors, 0x8019, service_descriptor);
  std::vector<std::uint8_t> section{0x9f, 0x00, 0x00};
  append_u16(section, 11);
  section.push_back(0xc7);
  section.push_back(0);
  section.push_back(0);
  append_u16(section, 4);
  section.push_back(0xff);
  append_u16(section, 101);
  section.push_back(0xff);
  append_u16(section, 0x8000U | descriptors.size());
  section.insert(section.end(), descriptors.begin(), descriptors.end());
  append_u32(section, 0);
  const auto section_length = section.size() - 3;
  section[1] = static_cast<std::uint8_t>(0xf0U | (section_length >> 8U));
  section[2] = static_cast<std::uint8_t>(section_length);
  std::vector<std::uint8_t> message{0x80, 0x00, 0x00};
  append_u16(message, section.size());
  message.insert(message.end(), section.begin(), section.end());
  return message;
}

inline std::vector<std::uint8_t> mh_tot_message() {
  std::vector<std::uint8_t> local_offset{
      'J', 'P', 'N', 0x05, 0x01, 0x00, 0x9e, 0x8c, 0x13, 0x00, 0x00, 0x02, 0x00,
  };
  std::vector<std::uint8_t> descriptors;
  descriptor(descriptors, 0x8023, local_offset);
  std::vector<std::uint8_t> section{0xa1, 0x00, 0x00, 0x9e, 0x8c, 0x12, 0x34, 0x56};
  append_u16(section, 0xf000U | descriptors.size());
  section.insert(section.end(), descriptors.begin(), descriptors.end());
  append_u32(section, 0);
  const auto section_length = section.size() - 3;
  section[1] = static_cast<std::uint8_t>(0x70U | (section_length >> 8U));
  section[2] = static_cast<std::uint8_t>(section_length);
  std::vector<std::uint8_t> message{0x80, 0x02, 0x00};
  append_u16(message, section.size());
  message.insert(message.end(), section.begin(), section.end());
  return message;
}

inline std::vector<std::uint8_t> mmtp_packet(const std::uint16_t packet_id,
                                             const std::uint32_t packet_sequence,
                                             const std::uint32_t delivery_timestamp,
                                             const bool random_access,
                                             const std::vector<std::uint8_t> &payload) {
  std::vector<std::uint8_t> result{
      static_cast<std::uint8_t>(random_access ? 1 : 0),
      0x00,
      static_cast<std::uint8_t>(packet_id >> 8U),
      static_cast<std::uint8_t>(packet_id),
  };
  append_u32(result, delivery_timestamp);
  append_u32(result, packet_sequence);
  result.insert(result.end(), payload.begin(), payload.end());
  return result;
}

inline std::vector<std::uint8_t> mpu_payload(const std::uint32_t mpu_sequence,
                                             const std::vector<std::uint8_t> &mfu,
                                             const std::uint32_t sample_number = 0) {
  std::vector<std::uint8_t> result;
  append_u16(result, 6 + 14 + mfu.size());
  result.push_back(0x28);
  result.push_back(0);
  append_u32(result, mpu_sequence);
  append_u32(result, 0);
  append_u32(result, sample_number);
  append_u32(result, 0);
  result.push_back(0);
  result.push_back(0);
  result.insert(result.end(), mfu.begin(), mfu.end());
  return result;
}

inline std::vector<std::uint8_t> fragmented_mpu_payload(const std::uint32_t mpu_sequence,
                                                        const std::uint8_t fragmentation,
                                                        const std::vector<std::uint8_t> &piece) {
  auto result = mpu_payload(mpu_sequence, piece);
  result[2] = static_cast<std::uint8_t>(0x28U | (fragmentation << 1U));
  return result;
}

inline std::vector<std::uint8_t> tlv_for_mmtp(const std::uint16_t context_id,
                                              const std::vector<std::uint8_t> &mmtp) {
  std::vector<std::uint8_t> payload{
      static_cast<std::uint8_t>((context_id << 4U) >> 8U),
      static_cast<std::uint8_t>(context_id << 4U),
      0x61,
  };
  payload.insert(payload.end(), mmtp.begin(), mmtp.end());
  return tlv(0x03, payload);
}

inline void append_video_access_unit(std::vector<std::uint8_t> &stream,
                                     const std::uint32_t first_packet_sequence) {
  const auto add_video = [&](const std::uint32_t sequence, const bool rap,
                             const std::vector<std::uint8_t> &mfu) {
    const auto packet =
        tlv_for_mmtp(1, mmtp_packet(0xf300, sequence, 100U << 16U, rap, mpu_payload(1, mfu)));
    stream.insert(stream.end(), packet.begin(), packet.end());
  };
  add_video(first_packet_sequence, true, {0, 0, 0, 2, 0x46, 0x01});
  add_video(first_packet_sequence + 1, false, {0, 0, 0, 3, 0x02, 0x01, 0x80});
  add_video(first_packet_sequence + 2, false, {0, 0, 0, 2, 0x46, 0x01});
}
} // namespace mmt_fixture
