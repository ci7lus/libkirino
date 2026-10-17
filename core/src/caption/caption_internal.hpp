// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "b24_context.hpp"
#include "kirino/caption.h"
#include <aribcaption/context.hpp>
#include <aribcaption/decoder.hpp>
#include <aribcaption/renderer.hpp>
#include <atomic>
#include <deque>
#include <memory>

struct KirinoCaptionImage {
  std::atomic<unsigned> references{1};
  KirinoCaptionImageView view{};
  aribcaption::RenderResult result;
  std::vector<KirinoCaptionRegionView> regions;
};

struct KirinoCaption {
  struct Document {
    uint64_t serial;
    size_t charge;
    std::unique_ptr<aribcaption::Caption> caption;
  };

  KirinoCaptionConfig config;
  aribcaption::Context context;
  std::unique_ptr<aribcaption::Decoder> decoder;
  aribcaption::Renderer renderer;
  kirino_b24::State state;
  std::deque<Document> timeline;
  size_t retained = 0;
  uint64_t serial = 0, rendered_serial = 0;
  int width = 0, height = 0;
  KirinoTime assembly_pts{};
  explicit KirinoCaption(KirinoCaptionConfig);
  KirinoStatus initialize();
  KirinoStatus feed(const KirinoPacketView &);
  KirinoStatus render(KirinoTime, int, int, KirinoCaptionImage &);
  void reset(uint64_t);
  std::unique_ptr<aribcaption::Decoder> stage(const kirino_b24::State &);
};

namespace kirino::caption {
bool milliseconds(KirinoTime, int64_t &) noexcept;
size_t charge(const aribcaption::Caption &) noexcept;
} // namespace kirino::caption
