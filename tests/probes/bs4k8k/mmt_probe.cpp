// SPDX-License-Identifier: MPL-2.0
// Fixture helpers are included read-only from libaribtlv 91bafe3 (MIT, 2026 huggy)
// or libaribcaption e214c13 (ISC, 2026 huggy). Their source notices are retained.
#include <cassert>
#include <iomanip>
#include <iostream>

#ifdef KIRINO_B62_PROBE
#define main upstream_b62_main
#include KIRINO_B62_FIXTURE_SOURCE
#undef main

int main() {
  const int upstream_result = upstream_b62_main();
  assert(upstream_result == 0);
  aribcaption::Context context;
  aribcaption::B62Decoder decoder(context);
  aribcaption::B62DocumentDecodeResult result;
  aribcaption::B62DecodeOptions options;
  options.document_pts = 0;
  aribcaption::B62ResourceContextView resources;
  const auto status = decoder.DecodeDocument(reinterpret_cast<const uint8_t *>(kBasicTTML),
                                             std::strlen(kBasicTTML), options, resources, result);
  assert(status == aribcaption::B62DecodeStatus::kGotCaption);
  assert(!result.captions.empty());
  assert(result.captions.front().pts == 200);
  assert(result.captions.front().plane_width == 3840);
  assert(result.captions.front().plane_height == 2160);
  aribcaption::B62DocumentDecodeResult mapped_result;
  options.document_pts = 10000;
  options.time_base_pts = 10000;
  decoder.Reset();
  const auto mapped_status =
      decoder.DecodeDocument(reinterpret_cast<const uint8_t *>(kBasicTTML), std::strlen(kBasicTTML),
                             options, resources, mapped_result);
  assert(mapped_status == aribcaption::B62DecodeStatus::kGotCaption);
  assert(mapped_result.captions.front().pts == 10200);
  std::cout << "{\"b62_decode_document\":true,\"upstream_cpp_suite\":true,"
               "\"captions\":"
            << result.captions.size() << ",\"first_pts_ms\":" << result.captions.front().pts
            << ",\"mapped_first_pts_ms\":" << mapped_result.captions.front().pts
            << ",\"width\":3840,\"height\":2160,\"renderer\":false}\n";
}
#else
#define main upstream_demuxer_main
#include KIRINO_MMT_FIXTURE_SOURCE
#undef main

namespace {
std::uint64_t payload_hash(const std::vector<std::uint8_t> &bytes) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (auto byte : bytes)
    hash = (hash ^ byte) * 1099511628211ULL;
  return hash;
}

void feed(TestSink &sink, const std::vector<std::uint8_t> &bytes, std::size_t begin,
          bool fragmented) {
  aribtlv::Demuxer parser(sink);
  if (fragmented) {
    for (std::size_t i = begin; i < bytes.size(); ++i)
      parser.push(&bytes[i], 1);
  } else {
    parser.push(bytes.data() + begin, bytes.size() - begin);
  }
  parser.flush();
}

void equivalent(const TestSink &left, const TestSink &right) {
  check(left.access_units.size() == right.access_units.size(), "sample count differs");
  for (std::size_t i = 0; i < left.access_units.size(); ++i) {
    const auto &a = left.access_units[i];
    const auto &b = right.access_units[i];
    check(a.codec == b.codec && a.track_id == b.track_id && a.data == b.data,
          "owned sample type, identity or payload differs");
    check(a.pts.value == b.pts.value && a.pts.timescale == b.pts.timescale &&
              a.dts.value == b.dts.value && a.dts.timescale == b.dts.timescale,
          "sample rational timestamp differs");
    check(a.random_access == b.random_access && a.component_tag == b.component_tag &&
              a.subtitle_timing_mode == b.subtitle_timing_mode &&
              a.subtitle_resources.size() == b.subtitle_resources.size(),
          "sample random access or subtitle metadata differs");
    for (std::size_t j = 0; j < a.subtitle_resources.size(); ++j) {
      check(a.subtitle_resources[j].data == b.subtitle_resources[j].data,
            "owned subtitle resource differs");
    }
  }
}
} // namespace

int main() {
  auto raw = discovery_stream();
  const auto bootstrap_offset = raw.size();
  const auto bootstrap = discovery_stream();
  raw.insert(raw.end(), bootstrap.begin(), bootstrap.end());
  const auto media_offset = raw.size();
  const auto add = [&](std::uint16_t id, std::uint32_t sequence, bool rap,
                       const std::vector<std::uint8_t> &mfu) {
    const auto packet =
        tlv_for_mmtp(1, mmtp_packet(id, sequence, 100U << 16U, rap, mpu_payload(1, mfu)));
    raw.insert(raw.end(), packet.begin(), packet.end());
  };
  append_video_access_unit(raw, 1);
  add(0xf310, 1, true, {0x11, 0x22});
  add(0xf310, 2, false, {0x33, 0x44});
  add(0xf330, 1, true, {0x30, 0x01, 0x00, 0x01, 0x04, 0x00, 0x03, 0x10, 0x00, 0x03, 'a', 'b', 'c'});
  add(0xf330, 2, false, {0x30, 0x01, 0x01, 0x01, 0x10, 0x00, 0x03, 'd', 'e', 'f'});
  TestSink continuous, split, fresh, insufficient;
  feed(continuous, raw, 0, false);
  feed(split, raw, 0, true);
  feed(fresh, raw, bootstrap_offset, false);
  feed(insufficient, raw, media_offset, false);
  equivalent(continuous, split);
  equivalent(continuous, fresh);
  check(insufficient.access_units.empty(), "media-only suffix fabricated discoverable samples");
  std::size_t counts[3]{};
  for (const auto &unit : continuous.access_units)
    ++counts[static_cast<int>(unit.codec)];
  check(counts[0] >= 1 && counts[1] >= 2 && counts[2] == 1,
        "HEVC, LOAS audio and TTML samples were not extracted");
  const auto video = std::find_if(continuous.access_units.begin(), continuous.access_units.end(),
                                  [](const auto &au) { return au.codec == aribtlv::Codec::Hevc; });
  check(video->data == std::vector<std::uint8_t>({0, 0, 1, 0x46, 1, 0, 0, 1, 2, 1, 0x80}),
        "HEVC Annex B bytes differ");
  std::cout << "{\"fresh_parser_equal\":true,\"one_byte_equal\":true,"
               "\"media_only_samples\":0,\"raw_bytes\":"
            << raw.size() << ",\"bootstrap_offset\":" << bootstrap_offset << ",\"raw_fnv1a64\":\""
            << std::hex << payload_hash(raw) << std::dec << "\",\"counts\":{\"hevc\":" << counts[0]
            << ",\"aac_latm\":" << counts[1] << ",\"ttml\":" << counts[2] << "},\"samples\":[";
  for (std::size_t i = 0; i < continuous.access_units.size(); ++i) {
    const auto &au = continuous.access_units[i];
    if (i)
      std::cout << ',';
    std::cout << "{\"codec\":" << static_cast<int>(au.codec) << ",\"bytes\":" << au.data.size()
              << ",\"fnv1a64\":\"" << std::hex << payload_hash(au.data) << std::dec
              << "\",\"pts\":" << au.pts.value << ",\"pts_scale\":" << au.pts.timescale
              << ",\"dts\":" << au.dts.value << ",\"dts_scale\":" << au.dts.timescale << '}';
  }
  std::cout << "]}\n";
}
#endif
