// SPDX-License-Identifier: MPL-2.0
// ARIB STD-B32 v3.5 Part 2 6.2.3(3) downmix state and the Apple bridge's
// explicit 22.2 -> 5.1 -> stereo conversion.
#include "KirinoFrameBridge.h"
#include "api/frame_internal.hpp"
#include "audio_downmix.hpp"
#include "check.hpp"
#include <AudioToolbox/AudioToolbox.h>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <kirino/input.h>
#include <map>
#include <memory>
#include <string>
extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
}

namespace {
namespace kd = kirino::decode;
using Bytes = std::vector<uint8_t>;

struct Bits {
  Bytes bytes;
  size_t count = 0;

  void put(uint32_t value, unsigned width) {
    for (unsigned i = width; i > 0; --i, ++count) {
      if (count % 8 == 0)
        bytes.push_back(0);
      bytes.back() |= uint8_t(((value >> (i - 1)) & 1u) << (7 - count % 8));
    }
  }
};

// Synthetic MPEG4_ancillary_data() bytes ahead of the B32 extension: the
// ancillary_data_sync, then arbitrary base fields the parser does not read.
const Bytes base{0xbc, 0x12, 0x34, 0x56};

// ARIB STD-B32 v3.5 Part 2 6.2.3(3)(d) extension syntax.
Bytes extension(bool coefficients, std::array<uint8_t, 6> index, int dialogue /* -1 absent */,
                bool extended_dialogue = false) {
  Bits w;
  w.put(0xbd, 8);
  w.put(coefficients, 1);
  if (coefficients) {
    for (size_t i = 0; i < 6; ++i)
      w.put(index[i], i < 5 ? 3 : 4);
    w.put(0, 4);
  } else
    w.put(0, 7);
  if (dialogue >= 0) {
    w.put(uint32_t(dialogue), 1);
    if (dialogue) {
      const unsigned chn_bits = 5; // 24 channels.
      w.put(2, chn_bits);
      w.put(4, 3);
      w.put(7, 3);
      w.put(0x6a706e, 24); // "jpn"
      w.put(3, 8);
      w.put('a', 8);
      w.put('b', 8);
      w.put('c', 8);
      w.put(0, chn_bits);
      w.put(3, 4);
      w.put(19, chn_bits);
      w.put(0, 4);
      w.put(extended_dialogue ? 1 : 0, 4);
      if (extended_dialogue) {
        w.put(0x656e67, 24);
        w.put(1, 8);
        w.put('x', 8);
      }
    }
    while (w.count % 8)
      w.put(0, 1);
  }
  Bytes out = base;
  out.insert(out.end(), w.bytes.begin(), w.bytes.end());
  return out;
}

constexpr std::array<uint8_t, 6> defaults{3, 3, 0, 4, 2, 7};

void b32_extension_syntax() {
  // Written without ext_dialogue_status after the downmix fields, the form
  // the supplied 8K recording uses: 0xBD, then 1 011 011 000 100 010 0111 0000.
  Bytes recording = base;
  recording.insert(recording.end(), {0xbd, 0xb6, 0x22, 0x70});
  CHECK(extension(true, defaults, -1) == recording);
  auto parsed = kd::parse_b32_extension(recording);
  CHECK(parsed && parsed->coefficients && parsed->index == defaults && !parsed->dialogue);
  // v3.5 form with ext_dialogue_status 0 and with dialogue information.
  parsed = kd::parse_b32_extension(extension(true, {0, 2, 4, 3, 0, 7}, 0));
  CHECK(parsed && parsed->coefficients &&
        parsed->index == (std::array<uint8_t, 6>{0, 2, 4, 3, 0, 7}));
  for (bool additional : {false, true}) {
    parsed = kd::parse_b32_extension(extension(true, defaults, 1, additional));
    CHECK(parsed && parsed->dialogue && parsed->index == defaults);
  }
  // Coefficients absent.
  for (int dialogue : {-1, 0}) {
    parsed = kd::parse_b32_extension(extension(false, {}, dialogue));
    CHECK(parsed && !parsed->coefficients);
  }
  // Malformed or short payloads are refused.
  auto refused = [](Bytes b) { CHECK(!kd::parse_b32_extension(b)); };
  refused({});
  refused({0xbc});
  refused(base); // No extension.
  auto wrong_sync = recording;
  wrong_sync[0] = 0xbb;
  refused(wrong_sync);
  refused(Bytes(recording.begin(), recording.end() - 1)); // Truncated coefficients.
  auto reserved = recording;
  reserved.back() |= 1;
  refused(reserved);
  auto zero_reserved = extension(false, {}, -1);
  zero_reserved.back() |= 1;
  refused(zero_reserved);
  auto trailing = extension(true, defaults, 0);
  trailing.push_back(0);
  refused(trailing);
  auto dialogue = extension(true, defaults, 1);
  dialogue.pop_back();
  refused(dialogue);
  // Two sync2 positions each ending the payload validly are ambiguous.
  refused({0xbc, 0xbd, 0xb6, 0xbd, 0x00});
}

void aac_element_records() {
  Bytes side{1, 0, 0, 2, 4, 0, 7, 0, 0, 11};
  side.insert(side.end(), {0xbc, 0x12});
  side.insert(side.end(), {5, 0, 3, 0, 0, 65});
  side.insert(side.end(), {0x4c, 0x80, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  auto records = kd::parse_aac_elements(side);
  CHECK(records && records->size() == 2);
  CHECK((*records)[0].kind == 4 && (*records)[0].phase == 7 && (*records)[0].payload.size() == 2);
  CHECK((*records)[1].kind == 5 && (*records)[1].bits == 65 && (*records)[1].payload.size() == 9);
  auto bad = side;
  bad[0] = 2;
  CHECK(!kd::parse_aac_elements(bad));
  bad = side;
  bad[7] = 1;
  CHECK(!kd::parse_aac_elements(bad));
  bad = side;
  bad.pop_back();
  CHECK(!kd::parse_aac_elements(bad));
  bad = side;
  bad.push_back(0);
  CHECK(!kd::parse_aac_elements(bad));
  CHECK(!kd::parse_aac_elements(Bytes{1, 0}));
}

void pce_matrix_mixdown() {
  auto pce = [](bool mono, bool stereo, int matrix) {
    Bits w;
    w.put(1, 2);
    w.put(3, 4);
    w.put(2, 4);
    w.put(0, 4);
    w.put(1, 4);
    w.put(1, 2);
    w.put(0, 3);
    w.put(0, 4);
    w.put(mono, 1);
    if (mono)
      w.put(5, 4);
    w.put(stereo, 1);
    if (stereo)
      w.put(6, 4);
    w.put(matrix >= 0, 1);
    if (matrix >= 0) {
      w.put(uint32_t(matrix), 2);
      w.put(1, 1);
    }
    w.put(0, 1);
    w.put(0, 4);
    w.put(1, 1);
    w.put(0, 4);
    w.put(1, 1);
    w.put(1, 4);
    w.put(0, 4);
    return std::pair{w.bytes, w.count};
  };
  // 5.1: C, L/R and Ls/Rs elements and one LFE, matrix_mixdown_idx 0.
  auto [zero, zero_bits] = pce(false, false, 0);
  auto parsed = kd::parse_pce_matrix_mixdown(zero, zero_bits);
  CHECK(parsed && *parsed && **parsed == 0);
  auto [none, none_bits] = pce(false, false, -1);
  parsed = kd::parse_pce_matrix_mixdown(none, none_bits);
  CHECK(parsed && !*parsed);
  auto [both, both_bits] = pce(true, true, 2);
  parsed = kd::parse_pce_matrix_mixdown(both, both_bits);
  CHECK(parsed && *parsed && **parsed == 2);
  CHECK(!kd::parse_pce_matrix_mixdown(both, 30));
  CHECK(!kd::parse_pce_matrix_mixdown({}, 0));
  CHECK(std::abs(kd::b21_surround_gain(0) - M_SQRT1_2) < 1e-12);
  CHECK(kd::b21_surround_gain(1) == 0.5 && kd::b21_surround_gain(3) == 0);
}

struct FrameOwner {
  AVFrame *frame = av_frame_alloc();

  ~FrameOwner() { av_frame_free(&frame); }
};

// A frame carrying one DSE and optionally one PCE record.
void attach(AVFrame *frame, const std::vector<std::pair<uint8_t, Bytes>> &elements) {
  Bytes side{1, 0, 0, uint8_t(elements.size())};
  for (const auto &[kind, payload] : elements) {
    const size_t bits = payload.size() * 8;
    side.insert(side.end(), {kind, 0, 0, 0, uint8_t(bits >> 8), uint8_t(bits)});
    side.insert(side.end(), payload.begin(), payload.end());
  }
  auto *sd = av_frame_new_side_data(frame, AV_FRAME_DATA_AAC_ELEMENTS, side.size());
  CHECK(sd);
  std::copy(side.begin(), side.end(), sd->data);
}

// FFmpeg's native 22.2 order as the core reports it.
std::array<KirinoAudioChannel, 24> arib_order() {
  return {KIRINO_CHANNEL_FRONT_LEFT,
          KIRINO_CHANNEL_FRONT_RIGHT,
          KIRINO_CHANNEL_FRONT_CENTER,
          KIRINO_CHANNEL_LFE,
          KIRINO_CHANNEL_BACK_LEFT,
          KIRINO_CHANNEL_BACK_RIGHT,
          KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER,
          KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER,
          KIRINO_CHANNEL_BACK_CENTER,
          KIRINO_CHANNEL_SIDE_LEFT,
          KIRINO_CHANNEL_SIDE_RIGHT,
          KIRINO_CHANNEL_TOP_CENTER,
          KIRINO_CHANNEL_TOP_FRONT_LEFT,
          KIRINO_CHANNEL_TOP_FRONT_CENTER,
          KIRINO_CHANNEL_TOP_FRONT_RIGHT,
          KIRINO_CHANNEL_TOP_BACK_LEFT,
          KIRINO_CHANNEL_TOP_BACK_CENTER,
          KIRINO_CHANNEL_TOP_BACK_RIGHT,
          KIRINO_CHANNEL_LFE2,
          KIRINO_CHANNEL_TOP_SIDE_LEFT,
          KIRINO_CHANNEL_TOP_SIDE_RIGHT,
          KIRINO_CHANNEL_BOTTOM_FRONT_CENTER,
          KIRINO_CHANNEL_BOTTOM_FRONT_LEFT,
          KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT};
}

void tracker_origin_and_revision() {
  kd::MixTracker tracker;
  auto next = [&](std::vector<std::pair<uint8_t, Bytes>> elements, KirinoAudioLayout layout) {
    FrameOwner f;
    if (!elements.empty())
      attach(f.frame, elements);
    return tracker.update(f.frame, layout);
  };
  auto mix = next({}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 1 && mix.surround_origin == KIRINO_MIX_DEFAULT && !mix.surround_unapplied);
  CHECK(std::equal(defaults.begin(), defaults.end(), mix.surround_index));
  CHECK(std::abs(mix.surround_gain[0] - std::pow(10., -4.5 / 20)) < 1e-6);
  CHECK(mix.surround_gain[2] == 1.f);
  CHECK(std::abs(mix.surround_gain[3] - std::pow(10., -6. / 20)) < 1e-6);
  CHECK(std::abs(mix.surround_gain[5] - std::pow(10., -3. / 20)) < 1e-6);
  CHECK(next({}, KIRINO_LAYOUT_22_2).revision == 1);
  // Signalled defaults change the origin, not the gains.
  mix = next({{4, extension(true, defaults, -1)}}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 2 && mix.surround_origin == KIRINO_MIX_SIGNALLED);
  CHECK(next({{4, extension(true, defaults, -1)}}, KIRINO_LAYOUT_22_2).revision == 2);
  // A coefficient-only update changes the revision.
  mix = next({{4, extension(true, {0, 0, 2, 4, 3, 7}, 0)}}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 3 && mix.surround_gain[0] == 1.f && mix.surround_index[4] == 3);
  // Absent coefficients, malformed DSE and a missing DSE keep the last state.
  CHECK(next({{4, extension(false, {}, -1)}}, KIRINO_LAYOUT_22_2).revision == 3);
  CHECK(next({{4, Bytes{0xbc, 0xbd, 0xb6}}}, KIRINO_LAYOUT_22_2).revision == 3);
  mix = next({}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 3 && mix.surround_index[0] == 0);
  // An index without a gain grounded in B32 is reported, not guessed: the
  // last applied mix is held, so the frame still converts.
  mix = next({{4, extension(true, {1, 3, 0, 4, 2, 7}, -1)}}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 4 && mix.surround_unapplied && mix.surround_origin == KIRINO_MIX_SIGNALLED);
  CHECK(mix.surround_index[0] == 0 && mix.surround_index[4] == 3 && mix.surround_gain[0] == 1.f);
  {
    const auto order = arib_order();
    CHECK(kd::downmix_matrix(mix, order.data(), 24, KIRINO_LAYOUT_22_2, kd::MixTarget::surround));
    CHECK(kd::downmix_matrix(mix, order.data(), 24, KIRINO_LAYOUT_22_2, kd::MixTarget::stereo));
  }
  CHECK(next({{4, extension(true, {0, 0, 2, 4, 7, 1}, -1)}}, KIRINO_LAYOUT_22_2).revision == 4);
  // A later printed set applies and clears the report.
  mix = next({{4, extension(true, defaults, -1)}}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 5 && !mix.surround_unapplied && mix.surround_index[0] == 3);
  // Unprinted indices before any applied signal hold the B32 defaults.
  tracker.reset();
  mix = next({{4, extension(true, {3, 3, 0, 4, 2, 0}, -1)}}, KIRINO_LAYOUT_22_2);
  CHECK(mix.revision == 6 && mix.surround_unapplied && mix.surround_origin == KIRINO_MIX_DEFAULT);
  CHECK(std::equal(defaults.begin(), defaults.end(), mix.surround_index));
  CHECK(std::abs(mix.surround_gain[5] - std::pow(10., -3. / 20)) < 1e-6);
  // A 5.1 layout starts from defaults; its PCE signals the stereo mix.
  mix = next({}, KIRINO_LAYOUT_5_1_SIDE);
  CHECK(mix.revision == 7 && mix.surround_origin == KIRINO_MIX_DEFAULT &&
        mix.stereo_origin == KIRINO_MIX_DEFAULT && !mix.surround_unapplied);
  CHECK(std::abs(mix.stereo_surround - M_SQRT1_2) < 1e-6 &&
        std::abs(mix.stereo_center - M_SQRT1_2) < 1e-6);
  // A 5.1 DSE does not touch the surround state.
  mix = next({{4, extension(true, {0, 0, 0, 0, 0, 7}, -1)}}, KIRINO_LAYOUT_5_1_SIDE);
  CHECK(mix.revision == 7 && mix.surround_origin == KIRINO_MIX_DEFAULT);
  Bits pce;
  for (auto [value, width] : std::initializer_list<std::pair<uint32_t, unsigned>>{{1, 2},
                                                                                  {3, 4},
                                                                                  {2, 4},
                                                                                  {0, 4},
                                                                                  {1, 4},
                                                                                  {1, 2},
                                                                                  {0, 3},
                                                                                  {0, 4},
                                                                                  {0, 1},
                                                                                  {0, 1},
                                                                                  {1, 1},
                                                                                  {1, 2},
                                                                                  {0, 1},
                                                                                  {0, 5},
                                                                                  {16, 5},
                                                                                  {17, 5},
                                                                                  {0, 4},
                                                                                  {0, 2},
                                                                                  {0, 8}})
    pce.put(value, width);
  mix = next({{5, pce.bytes}}, KIRINO_LAYOUT_5_1_SIDE);
  CHECK(mix.revision == 8 && mix.stereo_origin == KIRINO_MIX_SIGNALLED &&
        mix.stereo_surround == 0.5f);
  // Reset returns to defaults in a new revision.
  tracker.reset();
  mix = next({}, KIRINO_LAYOUT_5_1_SIDE);
  CHECK(mix.revision == 9 && mix.stereo_origin == KIRINO_MIX_DEFAULT);
}

// Independent statement of B32 6.2.3(3)(d) per input position: gains to
// L', R', C', LFE', Ls', Rs'.
std::array<double, 6> b32_row(KirinoAudioChannel in, const std::array<double, 6> &g) {
  const double g1 = g[0], g2 = g[1], g3 = g[2], g4 = g[3], g5 = g[4], g6 = g[5];
  switch (in) {
  case KIRINO_CHANNEL_FRONT_LEFT:
    return {1, 0, 0, 0, 0, 0};
  case KIRINO_CHANNEL_FRONT_RIGHT:
    return {0, 1, 0, 0, 0, 0};
  case KIRINO_CHANNEL_FRONT_CENTER:
    return {0, 0, 1, 0, 0, 0};
  case KIRINO_CHANNEL_LFE:
  case KIRINO_CHANNEL_LFE2:
    return {0, 0, 0, g6, 0, 0};
  case KIRINO_CHANNEL_BACK_LEFT:
    return {0, 0, 0, 0, 1, 0};
  case KIRINO_CHANNEL_BACK_RIGHT:
    return {0, 0, 0, 0, 0, 1};
  case KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER:
    return {g1, 0, g1, 0, 0, 0};
  case KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER:
    return {0, g1, g1, 0, 0, 0};
  case KIRINO_CHANNEL_BACK_CENTER:
    return {0, 0, 0, 0, g5, g5};
  case KIRINO_CHANNEL_SIDE_LEFT:
    return {g2, 0, 0, 0, g2, 0};
  case KIRINO_CHANNEL_SIDE_RIGHT:
    return {0, g2, 0, 0, 0, g2};
  case KIRINO_CHANNEL_TOP_CENTER:
    return {0, 0, g3 * g4, 0, g3 * g4, g3 * g4};
  case KIRINO_CHANNEL_TOP_FRONT_LEFT:
    return {g3, 0, 0, 0, 0, 0};
  case KIRINO_CHANNEL_TOP_FRONT_CENTER:
    return {0, 0, g3, 0, 0, 0};
  case KIRINO_CHANNEL_TOP_FRONT_RIGHT:
    return {0, g3, 0, 0, 0, 0};
  case KIRINO_CHANNEL_TOP_BACK_LEFT:
    return {0, 0, 0, 0, g3, 0};
  case KIRINO_CHANNEL_TOP_BACK_CENTER:
    return {0, 0, 0, 0, g3 * g5, g3 * g5};
  case KIRINO_CHANNEL_TOP_BACK_RIGHT:
    return {0, 0, 0, 0, 0, g3};
  case KIRINO_CHANNEL_TOP_SIDE_LEFT:
    return {g3 * g2, 0, 0, 0, g3 * g2, 0};
  case KIRINO_CHANNEL_TOP_SIDE_RIGHT:
    return {0, g3 * g2, 0, 0, 0, g3 * g2};
  case KIRINO_CHANNEL_BOTTOM_FRONT_CENTER:
    return {0, 0, g3, 0, 0, 0};
  case KIRINO_CHANNEL_BOTTOM_FRONT_LEFT:
    return {g3, 0, 0, 0, 0, 0};
  case KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT:
    return {0, g3, 0, 0, 0, 0};
  default:
    CHECK(false);
    return {};
  }
}

struct Synthetic {
  FrameOwner owner;
  KirinoFrameView view{};
  std::array<KirinoAudioChannel, 24> order{};

  Synthetic(const AVChannelLayout &layout, int samples) {
    auto *f = owner.frame;
    f->format = AV_SAMPLE_FMT_FLTP;
    f->sample_rate = 48000;
    f->nb_samples = samples;
    CHECK_EQ(av_channel_layout_copy(&f->ch_layout, &layout), 0);
    CHECK_EQ(av_frame_get_buffer(f, 0), 0);
    view.kind = KIRINO_MEDIA_AUDIO;
    view.channels = layout.nb_channels;
    view.sample_count = samples;
    view.sample_rate = 48000;
    view.plane_count = size_t(layout.nb_channels);
    view.planar = true;
    view.sample_format = KIRINO_SAMPLE_F32;
    AVChannelLayout arib = AV_CHANNEL_LAYOUT_22POINT2, side = AV_CHANNEL_LAYOUT_5POINT1,
                    back = AV_CHANNEL_LAYOUT_5POINT1_BACK;
    view.audio_layout = !av_channel_layout_compare(&layout, &arib)   ? KIRINO_LAYOUT_22_2
                        : !av_channel_layout_compare(&layout, &side) ? KIRINO_LAYOUT_5_1_SIDE
                        : !av_channel_layout_compare(&layout, &back) ? KIRINO_LAYOUT_5_1_BACK
                                                                     : KIRINO_LAYOUT_CUSTOM;
    // Decoded order as the core reports it.
    for (int i = 0; i < view.channels; ++i) {
      static const std::map<AVChannel, KirinoAudioChannel> names{
          {AV_CHAN_FRONT_LEFT, KIRINO_CHANNEL_FRONT_LEFT},
          {AV_CHAN_FRONT_RIGHT, KIRINO_CHANNEL_FRONT_RIGHT},
          {AV_CHAN_FRONT_CENTER, KIRINO_CHANNEL_FRONT_CENTER},
          {AV_CHAN_LOW_FREQUENCY, KIRINO_CHANNEL_LFE},
          {AV_CHAN_BACK_LEFT, KIRINO_CHANNEL_BACK_LEFT},
          {AV_CHAN_BACK_RIGHT, KIRINO_CHANNEL_BACK_RIGHT},
          {AV_CHAN_FRONT_LEFT_OF_CENTER, KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER},
          {AV_CHAN_FRONT_RIGHT_OF_CENTER, KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER},
          {AV_CHAN_BACK_CENTER, KIRINO_CHANNEL_BACK_CENTER},
          {AV_CHAN_SIDE_LEFT, KIRINO_CHANNEL_SIDE_LEFT},
          {AV_CHAN_SIDE_RIGHT, KIRINO_CHANNEL_SIDE_RIGHT},
          {AV_CHAN_TOP_CENTER, KIRINO_CHANNEL_TOP_CENTER},
          {AV_CHAN_TOP_FRONT_LEFT, KIRINO_CHANNEL_TOP_FRONT_LEFT},
          {AV_CHAN_TOP_FRONT_CENTER, KIRINO_CHANNEL_TOP_FRONT_CENTER},
          {AV_CHAN_TOP_FRONT_RIGHT, KIRINO_CHANNEL_TOP_FRONT_RIGHT},
          {AV_CHAN_TOP_BACK_LEFT, KIRINO_CHANNEL_TOP_BACK_LEFT},
          {AV_CHAN_TOP_BACK_CENTER, KIRINO_CHANNEL_TOP_BACK_CENTER},
          {AV_CHAN_TOP_BACK_RIGHT, KIRINO_CHANNEL_TOP_BACK_RIGHT},
          {AV_CHAN_LOW_FREQUENCY_2, KIRINO_CHANNEL_LFE2},
          {AV_CHAN_TOP_SIDE_LEFT, KIRINO_CHANNEL_TOP_SIDE_LEFT},
          {AV_CHAN_TOP_SIDE_RIGHT, KIRINO_CHANNEL_TOP_SIDE_RIGHT},
          {AV_CHAN_BOTTOM_FRONT_CENTER, KIRINO_CHANNEL_BOTTOM_FRONT_CENTER},
          {AV_CHAN_BOTTOM_FRONT_LEFT, KIRINO_CHANNEL_BOTTOM_FRONT_LEFT},
          {AV_CHAN_BOTTOM_FRONT_RIGHT, KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT}};
      order[size_t(i)] = names.at(av_channel_layout_channel_from_index(&layout, unsigned(i)));
    }
    view.channel_order = order.data();
  }

  void fill(float value) {
    for (int c = 0; c < view.channels; ++c)
      std::fill_n(reinterpret_cast<float *>(owner.frame->extended_data[c]), view.sample_count,
                  value);
  }

  float *plane(int c) { return reinterpret_cast<float *>(owner.frame->extended_data[c]); }
};

void matrix_impulses_and_stress() {
  auto mix = kd::default_mix();
  std::array<double, 6> g{};
  for (size_t i = 0; i < 6; ++i)
    g[i] = mix.surround_gain[i];
  // Also a signalled set where every coefficient differs.
  auto changed = mix;
  changed.surround_origin = KIRINO_MIX_SIGNALLED;
  for (auto [i, gain] : {std::pair{0, 1.f}, {1, float(M_SQRT1_2)}, {2, 0.5f}, {3, 0.f}, {4, 1.f}})
    changed.surround_gain[i] = gain;
  constexpr int samples = 64;
  for (const auto *candidate : {&mix, &changed}) {
    std::array<double, 6> gains{};
    for (size_t i = 0; i < 6; ++i)
      gains[i] = candidate->surround_gain[i];
    Synthetic frame(AV_CHANNEL_LAYOUT_22POINT2, samples);
    int contributing = 0;
    for (int c = 0; c < 24; ++c) {
      frame.fill(0);
      // Half scale keeps every single-input contribution below clipping.
      frame.plane(c)[0] = 0.5f;
      frame.plane(c)[samples - 1] = -0.25f;
      const auto expected = b32_row(frame.order[size_t(c)], gains);
      std::vector<float> surround, stereo;
      CHECK_EQ(kirino::apple::downmix_pcm(frame.owner.frame, frame.view, *candidate,
                                          kd::MixTarget::surround, surround),
               KIRINO_OK);
      CHECK_EQ(kirino::apple::downmix_pcm(frame.owner.frame, frame.view, *candidate,
                                          kd::MixTarget::stereo, stereo),
               KIRINO_OK);
      CHECK_EQ(surround.size(), size_t(samples) * 6);
      CHECK_EQ(stereo.size(), size_t(samples) * 2);
      bool any = false;
      for (size_t o = 0; o < 6; ++o) {
        CHECK(std::abs(surround[o] - 0.5 * expected[o]) < 1e-6);
        CHECK(std::abs(surround[(samples - 1) * 6 + o] + 0.25 * expected[o]) < 1e-6);
        for (int s = 1; s < samples - 1; ++s)
          CHECK(surround[size_t(s) * 6 + o] == 0.f);
        any |= expected[o] != 0;
      }
      // B21 Set3 from the 5.1 intermediate; LFE does not reach stereo.
      const double c_gain = M_SQRT1_2, k = M_SQRT1_2;
      const double lt = expected[0] + c_gain * expected[2] + k * expected[4];
      const double rt = expected[1] + c_gain * expected[2] + k * expected[5];
      CHECK(std::abs(stereo[0] - 0.5 * lt) < 1e-6 && std::abs(stereo[1] - 0.5 * rt) < 1e-6);
      CHECK(std::abs(stereo[(samples - 1) * 2] + 0.25 * lt) < 1e-6);
      const bool lfe = frame.order[size_t(c)] == KIRINO_CHANNEL_LFE ||
                       frame.order[size_t(c)] == KIRINO_CHANNEL_LFE2;
      if (lfe)
        CHECK(stereo[0] == 0.f && stereo[1] == 0.f && surround[3] != 0.f);
      else
        CHECK(surround[3] == 0.f);
      contributing +=
          any || (candidate == &changed && frame.order[size_t(c)] == KIRINO_CHANNEL_TOP_CENTER);
    }
    CHECK_EQ(contributing, 24);
    // Coherent full scale: every output is clipped at full scale, none wraps.
    for (float amplitude : {1.f, -1.f, 0.25f}) {
      frame.fill(amplitude);
      for (auto target : {kd::MixTarget::surround, kd::MixTarget::stereo}) {
        std::vector<float> out;
        CHECK_EQ(kirino::apple::downmix_pcm(frame.owner.frame, frame.view, *candidate, target, out),
                 KIRINO_OK);
        const size_t width = target == kd::MixTarget::surround ? 6 : 2;
        for (size_t s = 0; s < out.size(); ++s) {
          CHECK(std::isfinite(out[s]) && std::abs(out[s]) <= 1.f);
          if (std::abs(amplitude) == 1.f && (s % width) != 3)
            CHECK(out[s] == amplitude);
        }
      }
    }
    // Nonfinite input never produces nonfinite output.
    frame.fill(0.1f);
    frame.plane(5)[3] = NAN;
    frame.plane(7)[4] = INFINITY;
    std::vector<float> out;
    CHECK_EQ(kirino::apple::downmix_pcm(frame.owner.frame, frame.view, *candidate,
                                        kd::MixTarget::stereo, out),
             KIRINO_OK);
    for (float v : out)
      CHECK(std::isfinite(v));
  }
  // A reported unapplied signal still mixes with the held gains.
  auto held = mix;
  held.surround_unapplied = true;
  Synthetic arib(AV_CHANNEL_LAYOUT_22POINT2, samples);
  arib.fill(0);
  arib.plane(0)[0] = 0.5f;
  std::vector<float> out;
  CHECK_EQ(
      kirino::apple::downmix_pcm(arib.owner.frame, arib.view, held, kd::MixTarget::surround, out),
      KIRINO_OK);
  CHECK(out.size() == size_t(samples) * 6 && out[0] == 0.5f);
  // 5.1 to stereo for side and back surrounds, with a signalled k.
  const AVChannelLayout side = AV_CHANNEL_LAYOUT_5POINT1, back = AV_CHANNEL_LAYOUT_5POINT1_BACK;
  for (const auto *layout_pointer : {&side, &back}) {
    const auto &layout = *layout_pointer;
    Synthetic frame(layout, samples);
    auto five = mix;
    five.stereo_surround = 0.5f;
    for (int c = 0; c < 6; ++c) {
      frame.fill(0);
      frame.plane(c)[0] = 1;
      CHECK_EQ(kirino::apple::downmix_pcm(frame.owner.frame, frame.view, five,
                                          kd::MixTarget::stereo, out),
               KIRINO_OK);
      double lt = 0, rt = 0;
      switch (frame.order[size_t(c)]) {
      case KIRINO_CHANNEL_FRONT_LEFT:
        lt = 1;
        break;
      case KIRINO_CHANNEL_FRONT_RIGHT:
        rt = 1;
        break;
      case KIRINO_CHANNEL_FRONT_CENTER:
        lt = rt = M_SQRT1_2;
        break;
      case KIRINO_CHANNEL_SIDE_LEFT:
      case KIRINO_CHANNEL_BACK_LEFT:
        lt = 0.5;
        break;
      case KIRINO_CHANNEL_SIDE_RIGHT:
      case KIRINO_CHANNEL_BACK_RIGHT:
        rt = 0.5;
        break;
      default:
        break; // LFE
      }
      CHECK(std::abs(out[0] - lt) < 1e-6 && std::abs(out[1] - rt) < 1e-6);
    }
    // A 5.1 source has no surround downmix of its own.
    CHECK_EQ(kirino::apple::downmix_pcm(frame.owner.frame, frame.view, five,
                                        kd::MixTarget::surround, out),
             KIRINO_UNSUPPORTED);
  }
  // Unknown layouts are refused rather than relabelled by count.
  AVChannelLayout seven = AV_CHANNEL_LAYOUT_7POINT1;
  Synthetic other(seven, samples);
  CHECK_EQ(
      kirino::apple::downmix_pcm(other.owner.frame, other.view, mix, kd::MixTarget::stereo, out),
      KIRINO_UNSUPPORTED);
}

// Real 22.2 frames from the supplied BS8K recording, through the public
// decoder and kirino_apple_copy_audio_sample in each output mode.
struct File {
  FILE *f = nullptr;
  uint64_t size = 0;

  explicit File(const std::string &name) : f(std::fopen(name.c_str(), "rb")) {
    CHECK(f);
    fseeko(f, 0, SEEK_END);
    size = uint64_t(ftello(f));
    fseeko(f, 0, SEEK_SET);
  }

  ~File() { std::fclose(f); }

  KirinoSource source() {
    return {
        this,
        [](void *c) { return KirinoSourceInfo{true, true, true, static_cast<File *>(c)->size}; },
        [](void *c, uint8_t *out, size_t n) {
          auto &s = *static_cast<File *>(c);
          const auto offset = uint64_t(ftello(s.f));
          const auto got = std::fread(out, 1, n, s.f);
          return got ? KirinoReadResult{KIRINO_OK, got, offset}
                     : KirinoReadResult{std::feof(s.f) ? KIRINO_END : KIRINO_IO_ERROR, 0, offset};
        },
        [](void *c, int64_t offset, KirinoSeekWhence whence) {
          auto &s = *static_cast<File *>(c);
          const int origin = whence == KIRINO_SEEK_SET   ? SEEK_SET
                             : whence == KIRINO_SEEK_CUR ? SEEK_CUR
                                                         : SEEK_END;
          return fseeko(s.f, offset, origin) ? KirinoSeekResult{KIRINO_IO_ERROR, 0}
                                             : KirinoSeekResult{KIRINO_OK, int64_t(ftello(s.f))};
        },
        [](void *) {},
        [](void *) {},
        [](void *) {}};
  }
};

std::vector<AudioChannelLabel> labels(CMSampleBufferRef sample, uint32_t &channels) {
  auto format = CMSampleBufferGetFormatDescription(sample);
  channels = CMAudioFormatDescriptionGetStreamBasicDescription(format)->mChannelsPerFrame;
  size_t size = 0;
  const auto *layout = CMAudioFormatDescriptionGetChannelLayout(format, &size);
  CHECK(layout && layout->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions);
  std::vector<AudioChannelLabel> out;
  for (uint32_t i = 0; i < layout->mNumberChannelDescriptions; ++i)
    out.push_back(layout->mChannelDescriptions[i].mChannelLabel);
  return out;
}

std::vector<float> pcm(CMSampleBufferRef sample) {
  auto *block = CMSampleBufferGetDataBuffer(sample);
  std::vector<float> out(CMBlockBufferGetDataLength(block) / sizeof(float));
  CHECK_EQ(CMBlockBufferCopyDataBytes(block, 0, out.size() * sizeof(float), out.data()),
           kCMBlockBufferNoErr);
  return out;
}

void real_arib_frames(const std::string &fixture) {
  File file(fixture);
  auto source = file.source();
  KirinoInputConfig input_config{};
  input_config.wait_for_mmt_context = true;
  input_config.max_probe_bytes = input_config.max_retained_bytes = 16u << 20;
  input_config.max_probe_milliseconds = 600000;
  input_config.max_probe_reads = 1u << 20;
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, &input_config, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                            kirino_input_release);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  KirinoDemuxConfig config{};
  config.input = input;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);

  struct Track {
    KirinoTrackView view{};
    KirinoDecoder *decoder = nullptr;
    uint64_t epoch = 0;
  };

  std::map<uint64_t, Track> tracks;
  constexpr int wanted = 256;
  int checked = 0;
  double energy = 0, peak = 0;
  const std::vector<AudioChannelLabel> surround{
      kAudioChannelLabel_Left,         kAudioChannelLabel_Right,
      kAudioChannelLabel_Center,       kAudioChannelLabel_LFEScreen,
      kAudioChannelLabel_LeftSurround, kAudioChannelLabel_RightSurround};
  const std::vector<AudioChannelLabel> stereo{kAudioChannelLabel_Left, kAudioChannelLabel_Right};
  while (checked < wanted) {
    KirinoPacket *next = nullptr;
    const auto status = kirino_demux_next(raw, &next);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> packet(next,
                                                                           kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    if (p.codec != KIRINO_CODEC_AAC_LATM)
      continue;
    auto &t = tracks[p.track.value];
    if (!t.decoder || t.view.configuration_revision != p.configuration_revision) {
      kirino_decoder_destroy(t.decoder);
      t.decoder = nullptr;
      KirinoCatalog *catalog = nullptr;
      CHECK_EQ(kirino_demux_catalog(raw, &catalog), KIRINO_OK);
      std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> owner(
          catalog, kirino_catalog_release);
      const auto &c = *kirino_catalog_view(catalog);
      for (size_t n = 0; n < c.track_count; ++n)
        if (c.tracks[n].id.value == p.track.value)
          t.view = c.tracks[n];
      KirinoDecodeConfig decode{};
      decode.epoch = p.epoch;
      CHECK_EQ(kirino_decoder_create(&t.view, &decode, &t.decoder, nullptr), KIRINO_OK);
      t.epoch = p.epoch;
    }
    if (p.epoch != t.epoch) {
      kirino_decoder_reset(t.decoder, p.epoch);
      t.epoch = p.epoch;
    }
    if (kirino_decoder_send(t.decoder, next) != KIRINO_OK)
      continue;
    for (;;) {
      KirinoFrame *out = nullptr;
      if (kirino_decoder_receive(t.decoder, &out) != KIRINO_OK)
        break;
      std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)> frame(out,
                                                                          kirino_frame_release);
      const auto &v = *kirino_frame_view(out);
      if (v.channels != 24 || checked >= wanted)
        continue;
      KirinoAudioMix mix{};
      CHECK_EQ(kirino_frame_audio_mix(out, &mix), KIRINO_OK);
      CHECK(mix.surround_origin == KIRINO_MIX_SIGNALLED && !mix.surround_unapplied);
      CHECK(std::equal(defaults.begin(), defaults.end(), mix.surround_index));
      std::map<KirinoAppleAudioOutput, std::vector<float>> samples;
      for (auto mode :
           {KIRINO_APPLE_AUDIO_DIRECT, KIRINO_APPLE_AUDIO_SURROUND, KIRINO_APPLE_AUDIO_STEREO}) {
        CMSampleBufferRef sample = nullptr;
        CHECK_EQ(kirino_apple_copy_audio_sample(out, mode, &sample, nullptr), KIRINO_OK);
        uint32_t channels = 0;
        const auto got = labels(sample, channels);
        CHECK_EQ(CMSampleBufferGetNumSamples(sample), CMItemCount(v.sample_count));
        if (mode == KIRINO_APPLE_AUDIO_DIRECT)
          CHECK(channels == 24 && got.size() == 24);
        if (mode == KIRINO_APPLE_AUDIO_SURROUND)
          CHECK(channels == 6 && got == surround);
        if (mode == KIRINO_APPLE_AUDIO_STEREO)
          CHECK(channels == 2 && got == stereo);
        samples[mode] = pcm(sample);
        CFRelease(sample);
      }
      // The converted PCM equals an independent double-precision application
      // of the B32 and B21 laws to the decoded planes.
      const auto &direct = samples[KIRINO_APPLE_AUDIO_DIRECT];
      std::array<double, 6> g{};
      for (size_t i = 0; i < 6; ++i)
        g[i] = mix.surround_gain[i];
      for (int s = 0; s < v.sample_count; ++s) {
        std::array<double, 6> expected{};
        for (int c = 0; c < 24; ++c) {
          const auto row = b32_row(v.channel_order[c], g);
          for (size_t o = 0; o < 6; ++o)
            expected[o] += row[o] * direct[size_t(s) * 24 + size_t(c)];
        }
        const double lt = expected[0] + M_SQRT1_2 * expected[2] + M_SQRT1_2 * expected[4];
        const double rt = expected[1] + M_SQRT1_2 * expected[2] + M_SQRT1_2 * expected[5];
        auto clip = [](double x) { return std::clamp(x, -1., 1.); };
        for (size_t o = 0; o < 6; ++o)
          CHECK(std::abs(samples[KIRINO_APPLE_AUDIO_SURROUND][size_t(s) * 6 + o] -
                         clip(expected[o])) < 1e-5);
        CHECK(std::abs(samples[KIRINO_APPLE_AUDIO_STEREO][size_t(s) * 2] - clip(lt)) < 1e-5);
        CHECK(std::abs(samples[KIRINO_APPLE_AUDIO_STEREO][size_t(s) * 2 + 1] - clip(rt)) < 1e-5);
        energy += lt * lt + rt * rt;
        peak = std::max({peak, std::abs(lt), std::abs(rt)});
      }
      ++checked;
    }
  }
  for (auto &[id, t] : tracks)
    kirino_decoder_destroy(t.decoder);
  CHECK_EQ(checked, wanted);
  CHECK_GT(peak, 0.01); // Audible program audio reached the conversion.
  std::cerr << "real 22.2 frames converted=" << checked << " stereo energy=" << energy
            << " peak=" << peak << '\n';
}
} // namespace

int main(int argc, char **argv) {
  @autoreleasepool {
    try {
      aac_element_records();
      b32_extension_syntax();
      pce_matrix_mixdown();
      tracker_origin_and_revision();
      matrix_impulses_and_stress();
      if (argc > 1)
        real_arib_frames(argv[1]);
      else
        std::cerr << "UNPERFORMED real 22.2 frames: no fixture path\n";
    } catch (const std::exception &error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  return argc > 1 ? 0 : 77;
}
