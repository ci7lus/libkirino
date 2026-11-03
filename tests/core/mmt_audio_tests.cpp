// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "latm_initialization_fixture.hpp"
#include "mmt/latm.hpp"
#include <iostream>
#include <memory>
#include <optional>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
}
#include <atomic>
#include <cstring>

namespace {
using latm_fixture::Bits;

struct Element {
  uint8_t kind, tag;
  std::vector<uint8_t> payload{}; // DSE bytes.
  bool align = false;             // DSE data_byte_align_flag.
};

// Element order and tags of configuration 13, as written by the fixture.
const std::vector<Element> &surround() {
  static const auto value = [] {
    std::vector<Element> out;
    for (auto [kind, tag] : std::initializer_list<std::pair<uint8_t, uint8_t>>{{0, 0},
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
                                                                               {1, 7}})
      out.push_back({kind, tag});
    return out;
  }();
  return value;
}

void set(Bits &w, size_t at, uint32_t value, unsigned width) {
  for (unsigned i = 0; i < width; ++i, ++at) {
    auto &byte = w.bytes[at / 8];
    const uint8_t mask = uint8_t(1u << (7 - at % 8));
    byte = uint8_t((value >> (width - 1 - i) & 1) ? byte | mask : byte & ~mask);
  }
}

void silent_ics(Bits &w) {
  w.write(0, 8);
  w.write(0, 1);
  w.write(0, 2);
  w.write(0, 1);
  w.write(0, 6);
  w.write(0, 1);
  w.write(0, 1);
  w.write(0, 1);
  w.write(0, 1);
}

// Front elements only, as {is_cpe, tag} pairs; other element counts are zero.
using Front = std::vector<std::pair<bool, uint8_t>>;

void raw_pce(Bits &w, const Front &front, size_t block_start) {
  w.write(1, 2);
  w.write(3, 4);
  w.write(uint32_t(front.size()), 4);
  w.write(0, 4);
  w.write(0, 4);
  w.write(0, 2);
  w.write(0, 3);
  w.write(0, 4);
  w.write(0, 1);
  w.write(0, 1);
  w.write(0, 1);
  for (auto [cpe, tag] : front) {
    w.write(cpe, 1);
    w.write(tag, 4);
  }
  while ((w.count - block_start) % 8)
    w.write(0, 1);
  w.write(0, 8);
}

const Front two_sce{{false, 0}, {false, 1}};
// Absolute bit phase of the most recently generated raw_data_block.
size_t last_block_phase = 0;

struct Mux {
  unsigned configuration = 13;
  Front asc_front = two_sce; // ASC PCE for configuration 0.
  uint8_t fullness = 0;
  bool truncated = false;
};

// One LOAS AudioMuxElement whose raw_data_block holds the given elements.
// Elements of kind 5 write a raw PCE of front elements, one per payload byte:
// the low nibble is the tag and 0x80 marks a CPE.
std::vector<uint8_t> loas(const Mux &mux, const std::vector<Element> &elements,
                          size_t length_bytes = 1) {
  const auto configuration = mux.configuration;
  Bits w;
  w.write(0, 1);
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
    raw_pce(w, mux.asc_front, 0);
  }
  w.write(0, 3);
  w.write(mux.fullness, 8);
  w.write(0, 1);
  w.write(1, 1);
  w.write(0, 8);
  const auto length_at = w.count;
  for (size_t i = 0; i < length_bytes; ++i)
    w.write(0, 8);
  const auto start = w.count;
  last_block_phase = start % 8;
  for (const auto &e : elements) {
    w.write(e.kind, 3);
    w.write(e.tag, 4);
    switch (e.kind) {
    case 0:
    case 3:
      silent_ics(w);
      break;
    case 1:
      w.write(0, 1);
      silent_ics(w);
      silent_ics(w);
      break;
    case 4: {
      const auto count = e.payload.size();
      w.write(e.align, 1);
      w.write(uint32_t(std::min<size_t>(count, 255)), 8);
      if (count >= 255)
        w.write(uint32_t(count - 255), 8);
      // byte_alignment() is relative to the raw_data_block start.
      if (e.align)
        while ((w.count - start) % 8)
          w.write(0, 1);
      for (auto byte : e.payload)
        w.write(byte, 8);
      break;
    }
    case 5: {
      Front front;
      for (auto tag : e.payload)
        front.push_back({(tag & 0x80) != 0, uint8_t(tag & 15)});
      raw_pce(w, front, start);
      break;
    }
    }
  }
  if (mux.truncated) {
    // A CPE header claiming spectral data the block does not contain.
    w.write(1, 3);
    w.write(0, 4);
    w.write(1, 1);
    w.write(0xff, 8);
  } else
    w.write(7, 3);
  while ((w.count - start) % 8)
    w.write(0, 1);
  const auto payload = (w.count - start) / 8;
  // payloadLengthInfo occupies payload / 255 + 1 bytes ahead of the block, so
  // its size shifts byte alignment inside the block; rebuild until it agrees.
  if (payload / 255 + 1 != length_bytes)
    return loas(mux, elements, payload / 255 + 1);
  for (size_t i = 0; i < length_bytes; ++i)
    set(w, length_at + 8 * i, i + 1 < length_bytes ? 255 : uint32_t(payload % 255), 8);
  while (w.count % 8)
    w.write(0, 1);
  std::vector<uint8_t> out{0x56, uint8_t(0xe0 | w.bytes.size() >> 8), uint8_t(w.bytes.size())};
  out.insert(out.end(), w.bytes.begin(), w.bytes.end());
  return out;
}

struct Record {
  uint8_t kind, tag, phase;
  uint16_t bits;
  std::vector<uint8_t> payload;
};

std::optional<std::vector<Record>> records(const AVFrame *frame) {
  const auto *sd = av_frame_get_side_data(frame, AV_FRAME_DATA_AAC_ELEMENTS);
  if (!sd)
    return std::nullopt;
  const uint8_t *p = sd->data, *end = sd->data + sd->size;
  CHECK(sd->size >= 4);
  CHECK_EQ(p[0], 1);
  CHECK_EQ(p[1], 0);
  const unsigned count = unsigned(p[2]) << 8 | p[3];
  p += 4;
  std::vector<Record> out;
  for (unsigned i = 0; i < count; ++i) {
    CHECK(end - p >= 6);
    Record r{p[0], p[1], p[2], uint16_t(p[4] << 8 | p[5]), {}};
    CHECK_EQ(p[3], 0);
    p += 6;
    const size_t bytes = (r.bits + 7u) / 8u;
    CHECK(size_t(end - p) >= bytes);
    r.payload.assign(p, p + bytes);
    p += bytes;
    out.push_back(std::move(r));
  }
  CHECK(p == end);
  return out;
}

struct Codec {
  AVCodecContext *context = nullptr;

  explicit Codec(bool export_elements = true, const char *name = "aac_latm",
                 const char *dual_mono = nullptr) {
    const auto *codec = avcodec_find_decoder_by_name(name);
    CHECK(codec);
    context = avcodec_alloc_context3(codec);
    CHECK(context);
    if (export_elements)
      context->export_side_data |= AV_CODEC_EXPORT_DATA_AAC_ELEMENTS;
    if (dual_mono)
      CHECK_EQ(av_opt_set(context->priv_data, "dual_mono_mode", dual_mono, 0), 0);
    CHECK_EQ(avcodec_open2(context, codec, nullptr), 0);
  }

  ~Codec() { avcodec_free_context(&context); }

  // Returns the send status and the frame produced by this access unit.
  std::pair<int, std::unique_ptr<AVFrame, void (*)(AVFrame *)>>
  decode(const std::vector<uint8_t> &bytes) {
    std::unique_ptr<AVFrame, void (*)(AVFrame *)> frame(av_frame_alloc(),
                                                        [](AVFrame *f) { av_frame_free(&f); });
    auto *packet = av_packet_alloc();
    CHECK(packet);
    CHECK_EQ(av_new_packet(packet, int(bytes.size())), 0);
    std::copy(bytes.begin(), bytes.end(), packet->data);
    const int sent = avcodec_send_packet(context, packet);
    av_packet_free(&packet);
    if (sent < 0) {
      frame.reset();
      return {sent, std::move(frame)};
    }
    const int received = avcodec_receive_frame(context, frame.get());
    if (received < 0)
      frame.reset();
    return {received == AVERROR(EAGAIN) ? 0 : received, std::move(frame)};
  }
};

std::vector<Element> with(std::vector<Element> base, std::vector<Element> tail) {
  base.insert(base.end(), tail.begin(), tail.end());
  return base;
}

std::vector<uint8_t> pattern(size_t size, uint8_t seed) {
  std::vector<uint8_t> out(size);
  for (size_t i = 0; i < size; ++i)
    out[i] = uint8_t(seed + i * 7);
  return out;
}

// The generator must remain acceptable to the existing bounded LATM header owner.
void fixture_is_grounded_latm() {
  for (auto configuration : {13u, 0u}) {
    const auto bytes =
        loas({configuration}, configuration ? surround() : std::vector<Element>{{0, 0}, {0, 1}});
    const auto header = kirino::mmt::inspect_latm_header(bytes);
    CHECK(header.reason == kirino::mmt::LATMHeaderReason::acquired_crc_unverified);
    CHECK_EQ(header.header.channels, configuration ? 24 : 2);
  }
}

void ordered_dse_payloads_follow_a_decoded_frame() {
  Codec codec;
  const auto first = pattern(5, 0x11), second = pattern(510, 0x40), third = pattern(255, 0x80);
  auto [status, frame] = codec.decode(
      loas({}, with(surround(), {{4, 3, first}, {4, 9, second, true}, {4, 15, third}})));
  CHECK_EQ(status, 0);
  CHECK(frame);
  CHECK_EQ(frame->ch_layout.nb_channels, 24);
  CHECK_EQ(frame->nb_samples, 1024);
  const auto got = records(frame.get());
  CHECK(got && got->size() == 3);
  const std::vector<std::pair<uint8_t, const std::vector<uint8_t> *>> want{
      {3, &first}, {9, &second}, {15, &third}};
  for (size_t i = 0; i < want.size(); ++i) {
    const auto &r = (*got)[i];
    CHECK_EQ(r.kind, 4);
    CHECK_EQ(r.tag, want[i].first);
    CHECK_EQ(r.bits, want[i].second->size() * 8);
    CHECK(r.payload == *want[i].second);
  }
  // The block starts off a byte boundary, so absolute alignment would differ.
  CHECK(last_block_phase != 0);
  CHECK_EQ((*got)[1].phase, 0);
}

void absent_without_request_or_elements() {
  {
    Codec codec(false);
    auto [status, frame] = codec.decode(loas({}, with(surround(), {{4, 0, pattern(4, 1)}})));
    CHECK_EQ(status, 0);
    CHECK(frame);
    CHECK(!records(frame.get()));
  }
  Codec codec;
  auto [status, frame] = codec.decode(loas({}, surround()));
  CHECK_EQ(status, 0);
  CHECK(frame);
  CHECK(!records(frame.get()));
}

// A failure after a DSE in the same block publishes neither audio nor the DSE,
// and the next block carries only its own elements.
void failed_block_does_not_publish_or_leak() {
  Codec codec;
  auto [failed, none] =
      codec.decode(loas({13, two_sce, 0, true}, with(surround(), {{4, 2, pattern(8, 0x33)}})));
  CHECK(failed < 0);
  CHECK(!none);
  auto [status, frame] = codec.decode(loas({}, with(surround(), {{4, 6, pattern(3, 0x55)}})));
  CHECK_EQ(status, 0);
  CHECK(frame);
  const auto got = records(frame.get());
  CHECK(got && got->size() == 1);
  CHECK_EQ((*got)[0].tag, 6);
  CHECK((*got)[0].payload == pattern(3, 0x55));
  auto [plain, clean] = codec.decode(loas({}, surround()));
  CHECK_EQ(plain, 0);
  CHECK(clean);
  CHECK(!records(clean.get()));
}

void flush_keeps_retained_and_starts_clean() {
  Codec codec;
  auto [status, retained] = codec.decode(loas({}, with(surround(), {{4, 1, pattern(16, 0x21)}})));
  CHECK_EQ(status, 0);
  CHECK(retained);
  avcodec_flush_buffers(codec.context);
  auto [next, frame] = codec.decode(loas({}, surround()));
  CHECK_EQ(next, 0);
  CHECK(frame);
  CHECK(!records(frame.get()));
  const auto kept = records(retained.get());
  CHECK(kept && kept->size() == 1 && (*kept)[0].payload == pattern(16, 0x21));
}

// An applied raw PCE in the block is reported as coded, with its DSE order.
void raw_pce_is_reported_with_following_dse() {
  Codec codec;
  const auto dse = pattern(6, 0x70);
  auto [status, frame] = codec.decode(loas({0}, {{5, 0, {0, 1}}, {0, 0}, {0, 1}, {4, 2, dse}}));
  CHECK_EQ(status, 0);
  CHECK(frame);
  CHECK_EQ(frame->ch_layout.nb_channels, 2);
  const auto got = records(frame.get());
  CHECK(got && got->size() == 2);
  const auto &pce = (*got)[0];
  CHECK_EQ(pce.kind, 5);
  CHECK_EQ(pce.tag, 0);
  // raw_pce aligns its comment field to the block; reproduce the coded phase.
  Bits phased;
  for (unsigned i = 0; i < pce.phase; ++i)
    phased.write(0, 1);
  raw_pce(phased, two_sce, 0);
  Bits shifted;
  for (size_t i = pce.phase; i < phased.count; ++i)
    shifted.write(phased.bytes[i / 8] >> (7 - i % 8) & 1, 1);
  CHECK_EQ(pce.bits, shifted.count);
  CHECK(pce.payload == shifted.bytes);
  CHECK_EQ((*got)[1].kind, 4);
  CHECK((*got)[1].payload == dse);
  // An equal-shaped PCE with other tags is distinguishable in the record.
  auto [changed, other] = codec.decode(loas({0}, {{5, 0, {2, 3}}, {0, 2}, {0, 3}}));
  CHECK_EQ(changed, 0);
  CHECK(other);
  const auto again = records(other.get());
  CHECK(again && again->size() == 1 && (*again)[0].kind == 5);
  CHECK((*again)[0].payload != pce.payload);
}

std::atomic<unsigned> config_changes{0};

void count_changes(void *, int, const char *format, va_list) {
  if (std::strstr(format, "audio config changed"))
    ++config_changes;
}

// Configuration 0 can change its program config element without changing the
// sampling rate or channel configuration; the block must not decode under the
// stale layout. Repeating an equal configuration must not reconfigure.
void equal_rate_configuration_zero_change() {
  av_log_set_callback(count_changes);
  Codec codec;
  const Front cpe{{true, 0}};
  for (uint8_t fullness : {0, 0x40, 0x7f}) {
    auto [status, frame] = codec.decode(loas({0, two_sce, fullness}, {{0, 0}, {0, 1}}));
    CHECK_EQ(status, 0);
    CHECK(frame);
    CHECK_EQ(frame->ch_layout.nb_channels, 2);
  }
  CHECK_EQ(config_changes.load(), 0u);
  auto [status, frame] = codec.decode(loas({0, cpe}, {{1, 0}}));
  CHECK_EQ(status, 0);
  CHECK(frame);
  CHECK_EQ(frame->ch_layout.nb_channels, 2);
  CHECK_EQ(config_changes.load(), 1u);
  auto [back, again] = codec.decode(loas({0, two_sce}, {{0, 0}, {0, 1}}));
  CHECK_EQ(back, 0);
  CHECK(again);
  CHECK_EQ(config_changes.load(), 2u);
  av_log_set_callback(av_log_default_callback);
}

// An in-block PCE rewrites the decoder's channel configuration; repeating the
// same nonzero in-band configuration must still not reconfigure.
void in_block_pce_does_not_reconfigure() {
  av_log_set_callback(count_changes);
  config_changes = 0;
  Codec codec;
  for (int n = 0; n < 5; ++n) {
    auto [status, frame] = codec.decode(loas({2}, {{5, 0, {0x80}}, {1, 0}}));
    CHECK_EQ(status, 0);
    CHECK(frame);
    CHECK_EQ(frame->ch_layout.nb_channels, 2);
  }
  CHECK_EQ(config_changes.load(), 0u);
  av_log_set_callback(av_log_default_callback);
}

// Dual mono carries two SCEs; the selection decides which decoded plane each
// output channel presents.
void dual_mono_selection() {
  for (const char *mode : {"main", "sub", "both"}) {
    Codec codec(false, "aac_latm", mode);
    auto [status, frame] = codec.decode(loas({0, two_sce}, {{0, 0}, {0, 1}}));
    CHECK_EQ(status, 0);
    CHECK(frame);
    CHECK_EQ(frame->ch_layout.nb_channels, 2);
    // Each decoded plane has its own pool buffer; the selection repoints the
    // output channels at the chosen one.
    const std::string m(mode);
    CHECK(frame->buf[0] && frame->buf[1]);
    const auto *first = frame->buf[0]->data, *second = frame->buf[1]->data;
    CHECK(frame->extended_data[0] == (m == "sub" ? second : first));
    CHECK(frame->extended_data[1] == (m == "main" ? first : second));
  }
}
} // namespace

int main() {
  try {
    fixture_is_grounded_latm();
    ordered_dse_payloads_follow_a_decoded_frame();
    absent_without_request_or_elements();
    failed_block_does_not_publish_or_leak();
    flush_keeps_retained_and_starts_clean();
    raw_pce_is_reported_with_following_dse();
    equal_rate_configuration_zero_change();
    in_block_pce_does_not_reconfigure();
    dual_mono_selection();
    std::cout << "PASS AAC-LATM element observation, configuration change and dual mono\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
