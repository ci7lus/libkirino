// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "decode/decoder_internal.hpp"
#include "ts_fixture.hpp"
#include <kirino/decode.h>
#include <memory>
#include <string>
#include <vector>

namespace audio_test {
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;

struct Input {
  std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> catalog{nullptr,
                                                                            kirino_catalog_release};
  KirinoTrackView track{};
  std::vector<Packet> packets;
};

inline Input input(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  CHECK(f.good());
  f.seekg(0, std::ios::end);
  auto length = f.tellg();
  CHECK(length > 0);
  f.seekg(0);
  fixture::Bytes bytes(static_cast<size_t>(length));
  f.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(bytes.size()));
  CHECK(f.good());
  fixture::MemorySource memory(std::move(bytes));
  auto source = memory.source();
  KirinoDemux *raw = nullptr;
  auto opened = kirino_demux_open(&source, nullptr, &raw);
  if (opened != KIRINO_OK)
    throw std::runtime_error("audio input open status=" + std::to_string(int(opened)));
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  Input result;
  KirinoCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw, &catalog), KIRINO_OK);
  result.catalog.reset(catalog);
  auto *view = kirino_catalog_view(catalog);
  bool found = false;
  for (size_t n = 0; n < view->track_count; ++n)
    if (view->tracks[n].kind == KIRINO_MEDIA_AUDIO && !found) {
      result.track = view->tracks[n];
      found = true;
    }
  CHECK(found);
  for (;;) {
    KirinoPacket *p = nullptr;
    auto status = kirino_demux_next(raw, &p);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(p, kirino_packet_release);
    if (packet->view.track.value == result.track.id.value)
      result.packets.push_back(std::move(packet));
  }
  CHECK_GT(result.packets.size(), 20);
  return result;
}

inline Decoder decoder(const Input &input, KirinoAACSelection selection = KIRINO_AAC_DEFAULT) {
  KirinoDecoder *raw = nullptr;
  KirinoDecodeConfig config{};
  config.aac_selection = selection;
  CHECK_EQ(kirino_decoder_create(&input.track, &config, &raw, nullptr), KIRINO_OK);
  return {raw, kirino_decoder_destroy};
}

struct Output {
  size_t samples = 0, errors = 0;
  std::vector<std::array<uint64_t, 2>> hashes;
  std::vector<KirinoTime> pts;
  std::vector<uint64_t> formats;
  Frame first{nullptr, kirino_frame_release};
};

inline void receive(KirinoDecoder *d, Output &output, uint64_t epoch = 0) {
  for (size_t attempt = 0;; ++attempt) {
    CHECK_LE(attempt, 256);
    KirinoFrame *f = nullptr;
    auto status = kirino_decoder_receive(d, &f);
    if (status == KIRINO_END || status == KIRINO_AGAIN)
      break;
    if (status == KIRINO_INVALID_DATA) {
      ++output.errors;
      continue;
    }
    CHECK_EQ(status, KIRINO_OK);
    Frame owned(f, kirino_frame_release);
    auto *v = kirino_frame_view(f);
    CHECK_EQ(v->kind, KIRINO_MEDIA_AUDIO);
    CHECK_EQ(v->epoch, epoch);
    CHECK(v->pts.valid);
    CHECK_EQ(v->sample_format, KIRINO_SAMPLE_F32);
    CHECK(v->planar);
    output.samples += v->sample_count;
    output.pts.push_back(v->pts);
    output.formats.push_back(v->format_id);
    std::array<uint64_t, 2> hashes{14695981039346656037ULL, 14695981039346656037ULL};
    for (size_t channel = 0; channel < std::min(size_t(2), v->plane_count); ++channel)
      for (size_t n = 0; n < v->planes[channel].size; ++n) {
        hashes[channel] ^= v->planes[channel].data[n];
        hashes[channel] *= 1099511628211ULL;
      }
    output.hashes.push_back(hashes);
    if (!output.first)
      output.first = std::move(owned);
  }
}

inline void send(KirinoDecoder *d, const KirinoPacket *p, Output &output, uint64_t epoch = 0) {
  for (;;) {
    auto status = kirino_decoder_send(d, p);
    if (status == KIRINO_AGAIN) {
      receive(d, output, epoch);
      continue;
    }
    if (status == KIRINO_INVALID_DATA)
      ++output.errors;
    else if (status != KIRINO_OK)
      throw std::runtime_error("audio send status=" + std::to_string(int(status)));
    break;
  }
  receive(d, output, epoch);
}

inline void finish(KirinoDecoder *d, Output &output, uint64_t epoch = 0) {
  auto status = kirino_decoder_drain(d);
  while (status == KIRINO_AGAIN) {
    receive(d, output, epoch);
    status = kirino_decoder_drain(d);
  }
  if (status != KIRINO_OK && status != KIRINO_END)
    throw std::runtime_error("audio drain status=" + std::to_string(int(status)));
  receive(d, output, epoch);
}

inline Packet clone(const KirinoPacket *p) {
  auto result = std::make_unique<KirinoPacket>();
  result->native = av_packet_clone(p->native);
  CHECK(result->native);
  result->view = p->view;
  result->view.payload = result->native->data;
  return {result.release(), kirino_packet_release};
}
} // namespace audio_test
