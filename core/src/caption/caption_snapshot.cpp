// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include <limits>
#include <utility>
using kirino::api::boundary;

struct KirinoCaptionMetadataReservation {
  kirino::caption::Charge charge;

  KirinoCaptionMetadataReservation(kirino::caption::Budget budget, size_t bytes)
      : charge(std::move(budget), bytes + sizeof(*this), 1) {}
};

extern "C" KirinoStatus
kirino_caption_budget_reserve_metadata(KirinoCaptionBudget *budget, size_t bytes,
                                       KirinoCaptionMetadataReservation **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!budget || bytes > SIZE_MAX - sizeof(KirinoCaptionMetadataReservation))
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    *out = std::make_unique<KirinoCaptionMetadataReservation>(kirino::caption::share_budget(budget),
                                                              bytes)
               .release();
    return KIRINO_OK;
  });
}

extern "C" void
kirino_caption_metadata_reservation_release(KirinoCaptionMetadataReservation *reservation) {
  delete reservation;
}

extern "C" KirinoStatus
kirino_caption_budget_set_observer(KirinoCaptionBudget *b,
                                   const KirinoCaptionBudgetObserver *value) {
  if (!b || (value && (!value->capacity_changed || bool(value->retain) != bool(value->release) ||
                       (value->context && !value->retain))))
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto next = value ? std::make_shared<CaptionBudgetObserver>(*value) : nullptr;
    std::shared_ptr<CaptionBudgetObserver> old;
    {
      std::lock_guard lock(b->mutex);
      old = std::exchange(b->observer, std::move(next));
    }
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_caption_budget_create(const KirinoCaptionBudgetConfig *config,
                                                     KirinoCaptionBudget **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return boundary([&] {
    auto b = std::make_unique<KirinoCaptionBudget>();
    b->limits = config ? *config : KirinoCaptionBudgetConfig{};
    auto &l = b->limits;
    if (!l.max_document_bytes)
      l.max_document_bytes = 16 * 1024 * 1024;
    if (!l.max_snapshots)
      l.max_snapshots = 32;
    if (!l.max_image_bytes)
      l.max_image_bytes = 512 * 1024 * 1024;
    if (!l.max_images)
      l.max_images = 32;
    *out = b.release();
    return KIRINO_OK;
  });
}

extern "C" void kirino_caption_budget_retain(KirinoCaptionBudget *b) {
  if (b)
    b->refs.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_caption_budget_release(KirinoCaptionBudget *b) {
  if (b && b->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete b;
}

extern "C" KirinoCaptionUsage kirino_caption_budget_usage(const KirinoCaptionBudget *b) {
  if (!b)
    return {};
  std::lock_guard lock(b->mutex);
  return b->usage;
}

KirinoStatus KirinoCaption::advance(KirinoTime at) {
  if (at.epoch != config.epoch)
    return KIRINO_CANCELLED;
  int64_t pts = 0;
  if (!kirino::caption::milliseconds(at, pts))
    return KIRINO_INVALID_DATA;
  if (watermark.valid &&
      __int128(at.value) * watermark.timescale < __int128(watermark.value) * at.timescale)
    return KIRINO_CANCELLED;
  watermark = at;
  for (auto &items : timeline)
    while (items.size() > 1 && items[1]->caption->pts <= pts) {
      auto front = std::move(items.front());
      items.pop_front();
      forget(*front);
      ++content_revision;
    }
  return KIRINO_OK;
}

KirinoStatus KirinoCaption::select(const KirinoCaptionSelection &selection, KirinoTime at,
                                   KirinoCaptionSnapshot &out, bool reserve,
                                   KirinoTime *next_change) const {
  if (at.epoch != config.epoch)
    return KIRINO_CANCELLED;
  if (selection.component.value &&
      (selection.component.value != config.component.value ||
       selection.component.source.value != config.component.source.value))
    return KIRINO_CANCELLED;
  if (selection.plane != KIRINO_CAPTION_PLANE_UNKNOWN && selection.plane != config.plane)
    return KIRINO_CANCELLED;
  int64_t pts = 0;
  if (!kirino::caption::milliseconds(at, pts))
    return KIRINO_INVALID_DATA;
  if (reserve)
    out.reservation = std::make_unique<kirino::caption::Charge>(budget, sizeof(out), 1);
  if (next_change)
    *next_change = {0, 1000, config.epoch, false};
  auto &v = out.view;
  v.source = config.source;
  v.observation = config.observation;
  v.component = config.component;
  v.plane = config.plane;
  v.epoch = config.epoch;
  v.selection_revision = selection.revision;
  v.management_observed = state.catalog.observed;
  v.management_revision = state.catalog.catalog_revision;
  v.language_count = state.catalog.language_count;
  for (size_t i = 0; i < v.language_count; ++i) {
    const auto &l = state.catalog.languages[i];
    out.languages[i] = {l.language_tag,
                        uint32_t(l.iso6392[0]) << 16 | uint32_t(l.iso6392[1]) << 8 |
                            uint32_t(l.iso6392[2]),
                        bool(l.supported)};
  }
  v.languages = v.language_count ? out.languages.data() : nullptr;
  v.start.epoch = v.end.epoch = config.epoch;
  v.text = "";
  v.text_complete = true;
  // B62 has no B24 management data; its store is observed once created.
  v.state = state.catalog.observed || b62 ? KIRINO_CAPTION_PENDING : KIRINO_CAPTION_UNOBSERVED;
  out.max_image_bytes = config.max_image_bytes;
  out.max_regions = config.max_regions;
  // B62 has no B24 management tags; its one timeline is index 0 whatever the
  // selection names, and the snapshot reports the asset's subtitle_tag.
  unsigned tag = b62                                ? 0
                 : selection.has_language_tag       ? selection.language_tag
                 : state.catalog.selected_tag_valid ? state.catalog.selected_tag
                                                    : 0;
  v.language_tag = b62 && b62_subtitle ? b62_subtitle->tag : uint8_t(tag);
  if (selection.has_language_tag && state.catalog.observed) {
    bool found = false;
    for (unsigned i = 0; i < state.catalog.language_count; ++i)
      found |=
          state.catalog.languages[i].language_tag == tag && state.catalog.languages[i].supported;
    if (!found)
      return KIRINO_OK;
  }
  auto &items = timeline[tag];
  size_t index = 0;
  bool chosen = false;
  for (size_t i = 0; i < items.size() && items[i]->caption->pts <= pts; ++i) {
    index = i;
    chosen = true;
  }
  if (!chosen) {
    if (!items.empty()) {
      v.state = KIRINO_CAPTION_ABSENT;
      if (next_change)
        *next_change = {items.front()->caption->pts, 1000, config.epoch, true};
    }
    return KIRINO_OK;
  }
  out.document = items[index];
  const auto &doc = *out.document;
  const auto &caption = *doc.caption;
  int64_t end = INT64_MAX;
  if (caption.wait_duration != aribcaption::DURATION_INDEFINITE) {
    if (caption.wait_duration < 0 || caption.pts > INT64_MAX - caption.wait_duration)
      return KIRINO_INVALID_DATA;
    end = caption.pts + caption.wait_duration;
  }
  if (index + 1 < items.size())
    end = std::min(end, items[index + 1]->caption->pts);
  if (next_change) {
    int64_t next = end > pts ? end : INT64_MAX;
    if (index + 1 < items.size())
      next = std::min(next, items[index + 1]->caption->pts);
    *next_change = {next, 1000, config.epoch, next != INT64_MAX};
  }
  v.document_serial = doc.serial;
  v.start = {caption.pts, 1000, config.epoch, true};
  v.start_lower = {doc.start_lower, 1000, config.epoch, true};
  v.start_upper = {doc.start_upper, 1000, config.epoch, true};
  v.time_basis = doc.time_basis;
  v.end = {end, 1000, config.epoch, end != INT64_MAX};
  v.language = caption.iso6392_language_code;
  // A B62 cue showing only a resolved background image is available too.
  const bool visible =
      !caption.regions.empty() ||
      (doc.b62 && kirino::caption::b62_background_at(*doc.b62->value, caption.pts));
  v.state = pts >= end || !visible ? KIRINO_CAPTION_ABSENT : KIRINO_CAPTION_AVAILABLE;
  if (v.state == KIRINO_CAPTION_AVAILABLE) {
    v.text = caption.text.data();
    v.text_size = caption.text.size();
    v.text_complete = doc.text_complete;
  }
  return KIRINO_OK;
}
