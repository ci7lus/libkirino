// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "b24_context.hpp"
#include "caption_budget.hpp"
#include "mmt/sample.hpp"
#include <aribcaption/b62_decoder.hpp>
#include <aribcaption/context.hpp>
#include <aribcaption/decoder.hpp>
#include <aribcaption/renderer.hpp>
#include <array>
#include <atomic>
#include <deque>
#include <memory>

namespace kirino::caption {
// Default bound on the region images of one raster. The caption store and the
// renderer both apply it, and the smaller of the two takes effect. A region that
// needs the whole plane takes about 127 MiB at 7680 x 4320.
inline constexpr size_t default_image_bytes = 256 * 1024 * 1024;

// The sidecar of one B62 document (ruby, font faces, audio, backgrounds and
// their resolved resource bytes). Every cue of that document shares it and
// it is charged once, independent of how many cues or snapshots hold it.
struct B62Sidecar {
  std::shared_ptr<const aribcaption::B62DocumentSidecar> value;
  std::unique_ptr<Charge> reservation;
};

struct Document {
  std::shared_ptr<Charge> reservation;
  uint64_t serial = 0;
  uint8_t tag = 0;
  bool text_complete = true;
  KirinoCaptionTimeBasis time_basis = KIRINO_CAPTION_TIME_PES;
  int64_t start_lower = 0, start_upper = 0;
  std::shared_ptr<const aribcaption::Caption> caption;
  std::shared_ptr<const B62Sidecar> b62;
};

bool milliseconds(KirinoTime, int64_t &) noexcept;
size_t charge(const aribcaption::Caption &, int32_t max_width = 1920,
              int32_t max_height = 1080) noexcept;
size_t charge(const aribcaption::B62DocumentSidecar &);
// True when a background image resolved to a PNG or SVG image is shown at pts.
bool b62_background_shown(const aribcaption::B62BackgroundImage &, int64_t pts) noexcept;
// True when any background image of the sidecar is shown at pts.
bool b62_background_at(const aribcaption::B62DocumentSidecar &, int64_t pts) noexcept;
} // namespace kirino::caption

struct KirinoCaptionSnapshot {
  std::atomic<size_t> references{1};
  std::unique_ptr<kirino::caption::Charge> reservation;
  KirinoCaptionSnapshotView view{};
  std::array<KirinoCaptionLanguageView, 8> languages{};
  std::shared_ptr<const kirino::caption::Document> document;
  size_t max_image_bytes = 0, max_regions = 0;
};

struct KirinoCaptionImage {
  std::atomic<size_t> references{1};
  std::unique_ptr<kirino::caption::Charge> reservation;
  std::unique_ptr<kirino::caption::Charge> payload_reservation;
  KirinoCaptionImageView view{};
  aribcaption::RenderResult result;
  std::vector<KirinoCaptionRegionView> regions;
};

struct KirinoCaptionRenderer {
  using FontList = std::vector<std::string>;
  KirinoCaptionRenderConfig config{};
  FontList common_fonts;
  FontList applied_fonts;
  std::vector<std::pair<uint32_t, FontList>> language_fonts;
  size_t missing_families = 0, missing_glyphs = 0;
  aribcaption::Context context;
  aribcaption::Renderer renderer;
  KirinoCaptionPlane plane = KIRINO_CAPTION_PLANE_CAPTION;

  explicit KirinoCaptionRenderer(KirinoCaptionRenderConfig c) : config(c), renderer(context) {}

  KirinoStatus set_fonts(const KirinoCaptionFonts &);
  KirinoStatus render(const KirinoCaptionSnapshot &, const KirinoCaptionRenderRequest &,
                      KirinoCaptionImage &);
};

struct KirinoCaption {
  struct ResolvedTime {
    int64_t lower = 0, upper = 0;
    KirinoCaptionTimeBasis basis = KIRINO_CAPTION_TIME_PES;
  };

  struct Pending {
    std::shared_ptr<kirino::caption::Charge> reservation;
    uint64_t serial = 0;
    uint8_t tag = 0;
    KirinoTime detected{};
    int64_t physical_offset = -1;
    kirino_b24::TimeControl control{};
    std::optional<int64_t> offset_ms;
    std::shared_ptr<const KirinoClockEvidence> anchor;
    KirinoClockStamp anchor_stamp{};
    std::shared_ptr<aribcaption::Caption> caption;
  };

  KirinoCaptionConfig config;
  kirino::caption::Budget budget;
  std::unique_ptr<kirino::caption::Charge> context_reservation;
  aribcaption::Context context;
  std::array<std::unique_ptr<aribcaption::Decoder>, 8> decoders;
  std::unique_ptr<aribcaption::B62Decoder> b62;
  // The subtitle configuration the B62 decoder state was built under.
  std::optional<kirino::mmt::SubtitleConfiguration> b62_subtitle;
  kirino_b24::State state;
  std::array<std::deque<std::shared_ptr<const kirino::caption::Document>>, 8> timeline;
  std::deque<Pending> pending;
  std::optional<int64_t> offset_ms;
  size_t retained = 0;
  uint64_t serial = 0;
  uint64_t content_revision = 1;
  KirinoTime assembly_pts{};
  KirinoTime watermark{};
  int64_t assembly_offset = -1;
  explicit KirinoCaption(KirinoCaptionConfig);
  KirinoStatus initialize();
  KirinoStatus feed(const KirinoPacket &, const KirinoCaptionFeedClock *);
  KirinoStatus feed_b62(const KirinoPacket &);
  KirinoStatus select(const KirinoCaptionSelection &, KirinoTime, KirinoCaptionSnapshot &,
                      bool reserve = true, KirinoTime *next_change = nullptr) const;
  KirinoStatus advance(KirinoTime);
  KirinoStatus update_clock(const KirinoCaptionFeedClock *);
  KirinoStatus publish_ready(const KirinoCaptionFeedClock *);
  std::optional<ResolvedTime> resolve_time(const Pending &, const KirinoCaptionFeedClock *) const;
  void reset(uint64_t);
  void forget(const kirino::caption::Document &);
  std::unique_ptr<aribcaption::Decoder> stage(const kirino_b24::State &, uint8_t);

  uint32_t kind() const { return config.plane == KIRINO_CAPTION_PLANE_SUPERIMPOSE ? 1 : 0; }

  aribcaption::CaptionType caption_type() const {
    return kind() ? aribcaption::CaptionType::kSuperimpose : aribcaption::CaptionType::kCaption;
  }
};
